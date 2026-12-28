#include "render/skinning.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <type_traits>
#include <unordered_map>

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#define RADICAL_SKIN_NEON 1
#else
#define RADICAL_SKIN_NEON 0
#endif

#include "core/env_switch.h"
#include "core/log.h"
#include "core/frame_workers.h"
#include "core/profile.h"
#include "core/unity_math.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/scene_internal.h"
#include "render/sprite.h"

namespace radical::render {
namespace {

inline Vector3 unit(Vector3 v) {
    const float len2 = v.x * v.x + v.y * v.y + v.z * v.z;
    if (len2 == 0.0f) return {};
    if (std::fabs(len2 - 1.0f) <= 1e-4f) return v;
    const float inv = 1.0f / std::sqrt(len2);
    return {v.x * inv, v.y * inv, v.z * inv};
}

inline bool valid_weight(float w) {
    return (w > 0.0f && w <= 1.0f) || (w > 1.0f && std::isfinite(w));
}

inline void accumulate(Vector3& dst, Vector3 v, float weight) {
    dst.x += v.x * weight;
    dst.y += v.y * weight;
    dst.z += v.z * weight;
}

// True when upper 3x3 of column-major `m` is orthogonal with squared uniform scale `ref_s2`
// (M^T * M = ref_s2 * I, including reflections). When every valid bone shares the same `ref_s2 > 0`,
// M_i^{-T} = (1 / ref_s2) * M_i for all i, so unit(sum w_j M_j^{-T} n) == unit(sum w_j M_j n)
// and normal skinning reuses `pose_m` directly with zero normal-matrix inversion or loads.
inline bool is_uniform_orthogonal_3x3(const float* m, float& ref_s2, bool& has_ref) {
    const float d00 = m[0] * m[0] + m[1] * m[1] + m[2] * m[2];
    const float d11 = m[4] * m[4] + m[5] * m[5] + m[6] * m[6];
    const float d22 = m[8] * m[8] + m[9] * m[9] + m[10] * m[10];
    if (!has_ref) {
        if (!(d00 >= 1e-6f && d00 <= 1e6f)) return false;
        ref_s2 = d00;
        has_ref = true;
    }
    const float tol = 1e-4f * ref_s2;
    if (std::fabs(d00 - ref_s2) > tol || std::fabs(d11 - ref_s2) > tol || std::fabs(d22 - ref_s2) > tol) return false;
    const float d01 = m[0] * m[4] + m[1] * m[5] + m[2] * m[6];
    const float d02 = m[0] * m[8] + m[1] * m[9] + m[2] * m[10];
    const float d12 = m[4] * m[8] + m[5] * m[9] + m[6] * m[10];
    return std::fabs(d01) <= tol && std::fabs(d02) <= tol && std::fabs(d12) <= tol;
}

template <typename OutVertex>
inline void write_skinned_vertex(OutVertex& dst, Vector3 pos, Vector3 nrm, Vector4 tan) {
    dst.position = pos;
    dst.normal = nrm;
    if constexpr (std::is_same_v<OutVertex, SkinnedVertex>) dst.tangent = tan;
}

template <typename OutVertex>
inline void write_skinned_vertex_no_tan(OutVertex& dst, Vector3 pos, Vector3 nrm) {
    dst.position = pos;
    dst.normal = nrm;
    if constexpr (std::is_same_v<OutVertex, SkinnedVertex>) dst.tangent = {0.0f, 0.0f, 0.0f, 0.0f};
}

// Helper for rigid_single_bone_index(): scans integer index blobs (UInt32/SInt32/UInt16/UInt8)
// and verifies every vertex's valid in-bounds influences bind exclusively to one bone index k.
template <typename IndexT>
int32_t find_rigid_single_bone_typed(const IndexT* idx_src, size_t nv, int idim, int n_inf, size_t bind_count,
                                     const MeshBlob* weights, const float* wt_f, int wdim) {
    int32_t target = -1;
    if (!weights) {
        for (size_t v = 0; v < nv; ++v) {
            const uint32_t b0 = uint32_t(idx_src[v * size_t(idim)]);
            if (b0 >= bind_count) return -1;
            if (target < 0) {
                target = int32_t(b0);
            } else if (int32_t(b0) != target) {
                return -1;
            }
        }
        return target;
    }
    if (wt_f) {
        const int m = std::min(n_inf, wdim);
        for (size_t v = 0; v < nv; ++v) {
            const IndexT* isrc = idx_src + v * size_t(idim);
            const float* wsrc = wt_f + v * size_t(wdim);
            bool bound = false;
            for (int j = 0; j < m; ++j) {
                const float wj = wsrc[j];
                if (!valid_weight(wj)) continue;
                const uint32_t bj = uint32_t(isrc[j]);
                if (bj >= bind_count) continue;
                if (target < 0) {
                    target = int32_t(bj);
                } else if (int32_t(bj) != target) {
                    return -1;
                }
                bound = true;
            }
            if (!bound) return -1;
        }
        return target;
    }
    for (size_t v = 0; v < nv; ++v) {
        const IndexT* isrc = idx_src + v * size_t(idim);
        float w[4]{1, 0, 0, 0};
        weights->read_floats(v, w);
        bool bound = false;
        for (int j = 0; j < n_inf; ++j) {
            const float wj = w[j];
            if (!valid_weight(wj)) continue;
            const uint32_t bj = uint32_t(isrc[j]);
            if (bj >= bind_count) continue;
            if (target < 0) {
                target = int32_t(bj);
            } else if (int32_t(bj) != target) {
                return -1;
            }
            bound = true;
        }
        if (!bound) return -1;
    }
    return target;
}

#if RADICAL_SKIN_NEON
// ARMv7 NEONv1 helpers (strictly Cortex-A9 safe: no vfma*, no vaddvq*, no vdivq*/vsqrtq*,
// and zero NEON->ARM GPR transfers inside the vertex loop to avoid ~15-cycle VMOV stalls).

// 3-component normalization assuming lane 3 == 0.0f (zero mask load / vandq needed).
inline float32x4_t neon_unit3_z0(float32x4_t v) {
    const float32x4_t v2 = vmulq_f32(v, v);
    float32x2_t s = vpadd_f32(vget_low_f32(v2), vget_high_f32(v2));
    s = vpadd_f32(s, s);  // (len2, len2)
    const uint32x2_t nonzero = vcgt_f32(s, vdup_n_f32(0.0f));
    const float32x2_t safe_s = vbsl_f32(nonzero, s, vdup_n_f32(1.0f));
    float32x2_t e = vrsqrte_f32(safe_s);
    e = vmul_f32(e, vrsqrts_f32(vmul_f32(safe_s, e), e));
    e = vmul_f32(e, vrsqrts_f32(vmul_f32(safe_s, e), e));
    const float32x2_t inv = vbsl_f32(nonzero, e, vdup_n_f32(0.0f));
    return vmulq_lane_f32(v, inv, 0);
}

// Batch-normalizes 4 3-component vectors (each with lane 3 == 0.0f) in one 4-wide NEONv1
// vrsqrteq_f32 + 2 Newton-Raphson dependency chain (~4x lower latency per normal on Cortex-A9).
inline void neon_unit3_x4(float32x4_t& n0, float32x4_t& n1, float32x4_t& n2, float32x4_t& n3) {
    const float32x4_t sq0 = vmulq_f32(n0, n0);
    const float32x4_t sq1 = vmulq_f32(n1, n1);
    const float32x4_t sq2 = vmulq_f32(n2, n2);
    const float32x4_t sq3 = vmulq_f32(n3, n3);
    const float32x2_t p0 = vpadd_f32(vget_low_f32(sq0), vget_high_f32(sq0));
    const float32x2_t p1 = vpadd_f32(vget_low_f32(sq1), vget_high_f32(sq1));
    const float32x2_t p2 = vpadd_f32(vget_low_f32(sq2), vget_high_f32(sq2));
    const float32x2_t p3 = vpadd_f32(vget_low_f32(sq3), vget_high_f32(sq3));
    const float32x4_t len2 = vcombine_f32(vpadd_f32(p0, p1), vpadd_f32(p2, p3));
    const uint32x4_t nz = vcgtq_f32(len2, vdupq_n_f32(0.0f));
    const float32x4_t safe = vbslq_f32(nz, len2, vdupq_n_f32(1.0f));
    float32x4_t e = vrsqrteq_f32(safe);
    e = vmulq_f32(e, vrsqrtsq_f32(vmulq_f32(safe, e), e));
    e = vmulq_f32(e, vrsqrtsq_f32(vmulq_f32(safe, e), e));
    const float32x4_t inv = vbslq_f32(nz, e, vdupq_n_f32(0.0f));
    const float32x2_t inv_lo = vget_low_f32(inv);
    const float32x2_t inv_hi = vget_high_f32(inv);
    n0 = vmulq_lane_f32(n0, inv_lo, 0);
    n1 = vmulq_lane_f32(n1, inv_lo, 1);
    n2 = vmulq_lane_f32(n2, inv_hi, 0);
    n3 = vmulq_lane_f32(n3, inv_hi, 1);
}

inline float32x4_t neon_transform_point(const float* m, float32x2_t vp01, float32x2_t vp2) {
    float32x4_t p = vmlaq_lane_f32(vld1q_f32(m + 12), vld1q_f32(m + 0), vp01, 0);
    p = vmlaq_lane_f32(p, vld1q_f32(m + 4), vp01, 1);
    return vmlaq_lane_f32(p, vld1q_f32(m + 8), vp2, 0);
}

inline float32x4_t neon_transform_vec(const float* m, float32x2_t v01, float32x2_t v2) {
    float32x4_t r = vmulq_lane_f32(vld1q_f32(m + 0), v01, 0);
    r = vmlaq_lane_f32(r, vld1q_f32(m + 4), v01, 1);
    return vmlaq_lane_f32(r, vld1q_f32(m + 8), v2, 0);
}

inline float32x4_t neon_transform_point_cols(float32x4_t c0, float32x4_t c1, float32x4_t c2, float32x4_t c3,
                                             float32x2_t vp01, float32x2_t vp2) {
    float32x4_t p = vmlaq_lane_f32(c3, c0, vp01, 0);
    p = vmlaq_lane_f32(p, c1, vp01, 1);
    return vmlaq_lane_f32(p, c2, vp2, 0);
}

inline float32x4_t neon_transform_vec_cols(float32x4_t c0, float32x4_t c1, float32x4_t c2,
                                           float32x2_t v01, float32x2_t v2) {
    float32x4_t r = vmulq_lane_f32(c0, v01, 0);
    r = vmlaq_lane_f32(r, c1, v01, 1);
    return vmlaq_lane_f32(r, c2, v2, 0);
}

// Branchless 3-component normalization in NEONv1 using vrsqrte_f32 + 2 Newton-Raphson steps
// (~24-bit IEEE float32 precision). Zero vectors and NaNs map cleanly to (0, 0, 0) without NaN.
inline float32x4_t neon_unit3(float32x4_t v) {
    alignas(16) static constexpr uint32_t kMaskXYZRaw[4] = {0xffffffffu, 0xffffffffu, 0xffffffffu, 0u};
    const uint32x4_t mask_xyz = vld1q_u32(kMaskXYZRaw);
    const float32x4_t v2 = vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(vmulq_f32(v, v)), mask_xyz));
    float32x2_t s = vpadd_f32(vget_low_f32(v2), vget_high_f32(v2));
    s = vpadd_f32(s, s);  // (len2, len2)
    const uint32x2_t nonzero = vcgt_f32(s, vdup_n_f32(0.0f));
    const float32x2_t safe_s = vbsl_f32(nonzero, s, vdup_n_f32(1.0f));
    float32x2_t e = vrsqrte_f32(safe_s);
    e = vmul_f32(e, vrsqrts_f32(vmul_f32(safe_s, e), e));
    e = vmul_f32(e, vrsqrts_f32(vmul_f32(safe_s, e), e));
    const float32x2_t inv = vbsl_f32(nonzero, e, vdup_n_f32(0.0f));
    return vmulq_lane_f32(v, inv, 0);
}

inline void neon_store_vec3(Vector3& dst, float32x4_t v) {
    vst1_f32(&dst.x, vget_low_f32(v));
    vst1_lane_f32(&dst.z, vget_high_f32(v), 0);
}

template <typename OutVertex, bool HasTangents>
inline void neon_store_vertex(OutVertex& dst, float32x4_t p, float32x4_t n, float32x4_t t, float tw) {
    (void)t;
    (void)tw;
    neon_store_vec3(dst.position, p);
    neon_store_vec3(dst.normal, n);
    if constexpr (std::is_same_v<OutVertex, SkinnedVertex>) {
        if constexpr (HasTangents) {
            vst1_f32(&dst.tangent.x, vget_low_f32(t));
            vst1_lane_f32(&dst.tangent.z, vget_high_f32(t), 0);
            dst.tangent.w = tw;
        } else {
            dst.tangent = {0.0f, 0.0f, 0.0f, 0.0f};
        }
    }
}

template <typename OutVertex, bool HasTangents, bool AllUniformOrtho, typename IndexT>
void skin_fast_dim2_neon(size_t nv, size_t count, const Matrix4* pose_m, const Matrix4* norm_m, const uint8_t* valid_b,
                         const float* pos_f, const float* nrm_f, const float* tan_f, const float* wt_f,
                         const IndexT* idx_p, OutVertex* out_v) {
    (void)norm_m;
    (void)tan_f;
    const float32x4_t zero4 = vdupq_n_f32(0.0f);
    for (size_t v = 0; v < nv; ++v) {
        const float* ps = pos_f + v * 3;
        const float* ns = nrm_f + v * 3;
        const float* ws = wt_f + v * 2;
        const IndexT* is = idx_p + v * 2;
        const float w0 = ws[0], w1 = ws[1];
        const uint32_t i0 = uint32_t(is[0]), i1 = uint32_t(is[1]);
        const bool ok0 = valid_weight(w0) && i0 < count && valid_b[i0];
        const bool ok1 = valid_weight(w1) && i1 < count && valid_b[i1];

        if (!ok0 && !ok1) {
            const Vector3 vp{ps[0], ps[1], ps[2]};
            const Vector3 vn{ns[0], ns[1], ns[2]};
            if constexpr (HasTangents) {
                const float* ts = tan_f + v * 4;
                write_skinned_vertex(out_v[v], vp, vn, {ts[0], ts[1], ts[2], ts[3]});
            } else {
                write_skinned_vertex_no_tan(out_v[v], vp, vn);
            }
            continue;
        }

        const float32x2_t vp01 = vld1_f32(ps);
        const float32x2_t vp2 = vld1_dup_f32(ps + 2);
        const float32x2_t vn01 = vld1_f32(ns);
        const float32x2_t vn2 = vld1_dup_f32(ns + 2);
        float32x2_t vt01 = vdup_n_f32(0.0f), vt2 = vdup_n_f32(0.0f);
        float tw = 0.0f;
        if constexpr (HasTangents) {
            const float* ts = tan_f + v * 4;
            vt01 = vld1_f32(ts);
            vt2 = vld1_dup_f32(ts + 2);
            tw = ts[3];
        }

        if (ok0 && ok1) {
            const float* m0 = pose_m[i0].m;
            const float* m1 = pose_m[i1].m;
            const float sum = w0 + w1;
            float32x4_t p, n, t = zero4;
            if constexpr (AllUniformOrtho) {
                const float32x4_t c0 = vmlaq_n_f32(vmulq_n_f32(vld1q_f32(m0 + 0), w0), vld1q_f32(m1 + 0), w1);
                const float32x4_t c1 = vmlaq_n_f32(vmulq_n_f32(vld1q_f32(m0 + 4), w0), vld1q_f32(m1 + 4), w1);
                const float32x4_t c2 = vmlaq_n_f32(vmulq_n_f32(vld1q_f32(m0 + 8), w0), vld1q_f32(m1 + 8), w1);
                const float32x4_t c3 = vmlaq_n_f32(vmulq_n_f32(vld1q_f32(m0 + 12), w0), vld1q_f32(m1 + 12), w1);
                p = neon_transform_point_cols(c0, c1, c2, c3, vp01, vp2);
                n = neon_transform_vec_cols(c0, c1, c2, vn01, vn2);
                if constexpr (HasTangents) t = neon_unit3(neon_transform_vec_cols(c0, c1, c2, vt01, vt2));
            } else {
                const float32x4_t p0 = neon_transform_point(m0, vp01, vp2);
                const float32x4_t p1 = neon_transform_point(m1, vp01, vp2);
                p = vmlaq_n_f32(vmulq_n_f32(p0, w0), p1, w1);
                const float32x4_t n0 = neon_transform_vec(norm_m[i0].m, vn01, vn2);
                const float32x4_t n1 = neon_transform_vec(norm_m[i1].m, vn01, vn2);
                n = vmlaq_n_f32(vmulq_n_f32(n0, w0), n1, w1);
                if constexpr (HasTangents) {
                    const float32x4_t t0 = neon_transform_vec(m0, vt01, vt2);
                    const float32x4_t t1 = neon_transform_vec(m1, vt01, vt2);
                    t = neon_unit3(vmlaq_n_f32(vmulq_n_f32(t0, w0), t1, w1));
                }
            }
            if (std::fabs(sum - 1.0f) > 1e-6f) p = vmulq_n_f32(p, 1.0f / sum);
            neon_store_vertex<OutVertex, HasTangents>(out_v[v], p, neon_unit3(n), t, tw);
        } else {
            const uint32_t bi = ok0 ? i0 : i1;
            const float* mp = pose_m[bi].m;
            const float32x4_t c0 = vld1q_f32(mp + 0);
            const float32x4_t c1 = vld1q_f32(mp + 4);
            const float32x4_t c2 = vld1q_f32(mp + 8);
            const float32x4_t c3 = vld1q_f32(mp + 12);
            const float32x4_t p = neon_transform_point_cols(c0, c1, c2, c3, vp01, vp2);
            const float32x4_t n = AllUniformOrtho ? neon_transform_vec_cols(c0, c1, c2, vn01, vn2)
                                                  : neon_transform_vec(norm_m[bi].m, vn01, vn2);
            const float32x4_t t = HasTangents ? neon_unit3(neon_transform_vec_cols(c0, c1, c2, vt01, vt2)) : zero4;
            neon_store_vertex<OutVertex, HasTangents>(out_v[v], p, neon_unit3(n), t, tw);
        }
    }
}

template <typename OutVertex, bool HasTangents, bool AllUniformOrtho, typename IndexT>
void skin_fast_dim4_neon(size_t nv, size_t count, const Matrix4* pose_m, const Matrix4* norm_m, const uint8_t* valid_b,
                         const float* pos_f, const float* nrm_f, const float* tan_f, const float* wt_f,
                         const IndexT* idx_p, OutVertex* out_v) {
    (void)norm_m;
    (void)tan_f;
    const float32x4_t zero4 = vdupq_n_f32(0.0f);
    for (size_t v = 0; v < nv; ++v) {
        const float* ps = pos_f + v * 3;
        const float* ns = nrm_f + v * 3;
        const float* ws = wt_f + v * 4;
        const IndexT* is = idx_p + v * 4;
        const float w0 = ws[0], w1 = ws[1], w2 = ws[2], w3 = ws[3];

        // Common 1-bone shortcut inside 4-bone meshes.
        if (w1 == 0.0f && w2 == 0.0f && w3 == 0.0f) {
            const uint32_t i0 = uint32_t(is[0]);
            if (valid_weight(w0) && i0 < count && valid_b[i0]) {
                const float* mp = pose_m[i0].m;
                const float32x2_t vp01 = vld1_f32(ps), vp2 = vld1_dup_f32(ps + 2);
                const float32x2_t vn01 = vld1_f32(ns), vn2 = vld1_dup_f32(ns + 2);
                const float32x4_t c0 = vld1q_f32(mp + 0), c1 = vld1q_f32(mp + 4);
                const float32x4_t c2 = vld1q_f32(mp + 8), c3 = vld1q_f32(mp + 12);
                const float32x4_t p = neon_transform_point_cols(c0, c1, c2, c3, vp01, vp2);
                const float32x4_t n = AllUniformOrtho ? neon_transform_vec_cols(c0, c1, c2, vn01, vn2)
                                                      : neon_transform_vec(norm_m[i0].m, vn01, vn2);
                float32x4_t t = zero4;
                float tw = 0.0f;
                if constexpr (HasTangents) {
                    const float* ts = tan_f + v * 4;
                    t = neon_unit3(neon_transform_vec_cols(c0, c1, c2, vld1_f32(ts), vld1_dup_f32(ts + 2)));
                    tw = ts[3];
                }
                neon_store_vertex<OutVertex, HasTangents>(out_v[v], p, neon_unit3(n), t, tw);
            } else {
                const Vector3 vp{ps[0], ps[1], ps[2]};
                const Vector3 vn{ns[0], ns[1], ns[2]};
                if constexpr (HasTangents) {
                    const float* ts = tan_f + v * 4;
                    write_skinned_vertex(out_v[v], vp, vn, {ts[0], ts[1], ts[2], ts[3]});
                } else {
                    write_skinned_vertex_no_tan(out_v[v], vp, vn);
                }
            }
            continue;
        }

        const float32x2_t vp01 = vld1_f32(ps), vp2 = vld1_dup_f32(ps + 2);
        const float32x2_t vn01 = vld1_f32(ns), vn2 = vld1_dup_f32(ns + 2);
        float32x2_t vt01 = vdup_n_f32(0.0f), vt2 = vdup_n_f32(0.0f);
        float tw = 0.0f;
        if constexpr (HasTangents) {
            const float* ts = tan_f + v * 4;
            vt01 = vld1_f32(ts);
            vt2 = vld1_dup_f32(ts + 2);
            tw = ts[3];
        }

        // Common 2-bone shortcut inside 4-bone meshes.
        if (w2 == 0.0f && w3 == 0.0f) {
            const uint32_t i0 = uint32_t(is[0]), i1 = uint32_t(is[1]);
            const bool ok0 = valid_weight(w0) && i0 < count && valid_b[i0];
            const bool ok1 = valid_weight(w1) && i1 < count && valid_b[i1];
            if (ok0 && ok1) {
                const float* m0 = pose_m[i0].m;
                const float* m1 = pose_m[i1].m;
                const float sum = w0 + w1;
                float32x4_t p, n, t = zero4;
                if constexpr (AllUniformOrtho) {
                    const float32x4_t c0 = vmlaq_n_f32(vmulq_n_f32(vld1q_f32(m0 + 0), w0), vld1q_f32(m1 + 0), w1);
                    const float32x4_t c1 = vmlaq_n_f32(vmulq_n_f32(vld1q_f32(m0 + 4), w0), vld1q_f32(m1 + 4), w1);
                    const float32x4_t c2 = vmlaq_n_f32(vmulq_n_f32(vld1q_f32(m0 + 8), w0), vld1q_f32(m1 + 8), w1);
                    const float32x4_t c3 = vmlaq_n_f32(vmulq_n_f32(vld1q_f32(m0 + 12), w0), vld1q_f32(m1 + 12), w1);
                    p = neon_transform_point_cols(c0, c1, c2, c3, vp01, vp2);
                    n = neon_transform_vec_cols(c0, c1, c2, vn01, vn2);
                    if constexpr (HasTangents) t = neon_unit3(neon_transform_vec_cols(c0, c1, c2, vt01, vt2));
                } else {
                    const float32x4_t p0 = neon_transform_point(m0, vp01, vp2);
                    const float32x4_t p1 = neon_transform_point(m1, vp01, vp2);
                    p = vmlaq_n_f32(vmulq_n_f32(p0, w0), p1, w1);
                    const float32x4_t n0 = neon_transform_vec(norm_m[i0].m, vn01, vn2);
                    const float32x4_t n1 = neon_transform_vec(norm_m[i1].m, vn01, vn2);
                    n = vmlaq_n_f32(vmulq_n_f32(n0, w0), n1, w1);
                    if constexpr (HasTangents) {
                        const float32x4_t t0 = neon_transform_vec(m0, vt01, vt2);
                        const float32x4_t t1 = neon_transform_vec(m1, vt01, vt2);
                        t = neon_unit3(vmlaq_n_f32(vmulq_n_f32(t0, w0), t1, w1));
                    }
                }
                if (std::fabs(sum - 1.0f) > 1e-6f) p = vmulq_n_f32(p, 1.0f / sum);
                neon_store_vertex<OutVertex, HasTangents>(out_v[v], p, neon_unit3(n), t, tw);
                continue;
            }
        }

        float sum = 0.0f;
        if constexpr (AllUniformOrtho) {
            float32x4_t c0 = zero4, c1 = zero4, c2 = zero4, c3 = zero4;
            for (int j = 0; j < 4; ++j) {
                const float wj = ws[j];
                if (!valid_weight(wj)) continue;
                const uint32_t ij = uint32_t(is[j]);
                if (ij >= count || !valid_b[ij]) continue;
                const float* mj = pose_m[ij].m;
                c0 = vmlaq_n_f32(c0, vld1q_f32(mj + 0), wj);
                c1 = vmlaq_n_f32(c1, vld1q_f32(mj + 4), wj);
                c2 = vmlaq_n_f32(c2, vld1q_f32(mj + 8), wj);
                c3 = vmlaq_n_f32(c3, vld1q_f32(mj + 12), wj);
                sum += wj;
            }
            if (sum == 0.0f) {
                const Vector3 vp{ps[0], ps[1], ps[2]};
                const Vector3 vn{ns[0], ns[1], ns[2]};
                if constexpr (HasTangents) {
                    const float* ts = tan_f + v * 4;
                    write_skinned_vertex(out_v[v], vp, vn, {ts[0], ts[1], ts[2], ts[3]});
                } else {
                    write_skinned_vertex_no_tan(out_v[v], vp, vn);
                }
            } else {
                float32x4_t p = neon_transform_point_cols(c0, c1, c2, c3, vp01, vp2);
                if (std::fabs(sum - 1.0f) > 1e-6f) p = vmulq_n_f32(p, 1.0f / sum);
                const float32x4_t n = neon_unit3(neon_transform_vec_cols(c0, c1, c2, vn01, vn2));
                const float32x4_t t = HasTangents ? neon_unit3(neon_transform_vec_cols(c0, c1, c2, vt01, vt2)) : zero4;
                neon_store_vertex<OutVertex, HasTangents>(out_v[v], p, n, t, tw);
            }
        } else {
            float32x4_t p = zero4, n = zero4, t = zero4;
            for (int j = 0; j < 4; ++j) {
                const float wj = ws[j];
                if (!valid_weight(wj)) continue;
                const uint32_t ij = uint32_t(is[j]);
                if (ij >= count || !valid_b[ij]) continue;
                p = vmlaq_n_f32(p, neon_transform_point(pose_m[ij].m, vp01, vp2), wj);
                n = vmlaq_n_f32(n, neon_transform_vec(norm_m[ij].m, vn01, vn2), wj);
                if constexpr (HasTangents) t = vmlaq_n_f32(t, neon_transform_vec(pose_m[ij].m, vt01, vt2), wj);
                sum += wj;
            }
            if (sum == 0.0f) {
                const Vector3 vp{ps[0], ps[1], ps[2]};
                const Vector3 vn{ns[0], ns[1], ns[2]};
                if constexpr (HasTangents) {
                    const float* ts = tan_f + v * 4;
                    write_skinned_vertex(out_v[v], vp, vn, {ts[0], ts[1], ts[2], ts[3]});
                } else {
                    write_skinned_vertex_no_tan(out_v[v], vp, vn);
                }
            } else {
                if (std::fabs(sum - 1.0f) > 1e-6f) p = vmulq_n_f32(p, 1.0f / sum);
                if constexpr (HasTangents) t = neon_unit3(t);
                neon_store_vertex<OutVertex, HasTangents>(out_v[v], p, neon_unit3(n), t, tw);
            }
        }
    }
}
#endif  // RADICAL_SKIN_NEON

template <typename OutVertex, bool HasTangents, bool AllUniformOrtho, typename IndexT>
void skin_fast_dim2_scalar(size_t nv, size_t count, const Matrix4* pose_m, const Matrix4* norm_m,
                           const uint8_t* valid_b, const float* pos_f, const float* nrm_f, const float* tan_f,
                           const float* wt_f, const IndexT* idx_p, OutVertex* out_v) {
    (void)norm_m;
    (void)tan_f;
    for (size_t v = 0; v < nv; ++v) {
        const float* ps = pos_f + v * 3;
        const float* ns = nrm_f + v * 3;
        const float* ws = wt_f + v * 2;
        const IndexT* is = idx_p + v * 2;
        const Vector3 vp{ps[0], ps[1], ps[2]};
        const Vector3 vn{ns[0], ns[1], ns[2]};
        const float w0 = ws[0], w1 = ws[1];
        const uint32_t i0 = uint32_t(is[0]), i1 = uint32_t(is[1]);
        const bool ok0 = valid_weight(w0) && i0 < count && valid_b[i0];
        const bool ok1 = valid_weight(w1) && i1 < count && valid_b[i1];
        if (ok0 && ok1) {
            const Matrix4& pm0 = pose_m[i0];
            const Matrix4& pm1 = pose_m[i1];
            const Vector3 p0 = pm0.point(vp), p1 = pm1.point(vp);
            const Vector3 n0 = (AllUniformOrtho ? pm0 : norm_m[i0]).vector(vn);
            const Vector3 n1 = (AllUniformOrtho ? pm1 : norm_m[i1]).vector(vn);
            const float sum = w0 + w1;
            Vector3 p{p0.x * w0 + p1.x * w1, p0.y * w0 + p1.y * w1, p0.z * w0 + p1.z * w1};
            if (std::fabs(sum - 1.0f) > 1e-6f) {
                const float inv_sum = 1.0f / sum;
                p = {p.x * inv_sum, p.y * inv_sum, p.z * inv_sum};
            }
            const Vector3 n = unit({n0.x * w0 + n1.x * w1, n0.y * w0 + n1.y * w1, n0.z * w0 + n1.z * w1});
            if constexpr (HasTangents) {
                const float* ts = tan_f + v * 4;
                const Vector3 vt{ts[0], ts[1], ts[2]};
                const Vector3 t0 = pm0.vector(vt), t1 = pm1.vector(vt);
                const Vector3 t = unit({t0.x * w0 + t1.x * w1, t0.y * w0 + t1.y * w1, t0.z * w0 + t1.z * w1});
                write_skinned_vertex(out_v[v], p, n, {t.x, t.y, t.z, ts[3]});
            } else {
                write_skinned_vertex_no_tan(out_v[v], p, n);
            }
        } else if (ok0 || ok1) {
            const uint32_t bi = ok0 ? i0 : i1;
            const Matrix4& pm = pose_m[bi];
            const Vector3 p = pm.point(vp);
            const Vector3 n = unit((AllUniformOrtho ? pm : norm_m[bi]).vector(vn));
            if constexpr (HasTangents) {
                const float* ts = tan_f + v * 4;
                const Vector3 t = unit(pm.vector({ts[0], ts[1], ts[2]}));
                write_skinned_vertex(out_v[v], p, n, {t.x, t.y, t.z, ts[3]});
            } else {
                write_skinned_vertex_no_tan(out_v[v], p, n);
            }
        } else {
            if constexpr (HasTangents) {
                const float* ts = tan_f + v * 4;
                write_skinned_vertex(out_v[v], vp, vn, {ts[0], ts[1], ts[2], ts[3]});
            } else {
                write_skinned_vertex_no_tan(out_v[v], vp, vn);
            }
        }
    }
}

template <typename OutVertex, bool HasTangents, bool AllUniformOrtho, typename IndexT>
void skin_fast_dim4_scalar(size_t nv, size_t count, const Matrix4* pose_m, const Matrix4* norm_m,
                           const uint8_t* valid_b, const float* pos_f, const float* nrm_f, const float* tan_f,
                           const float* wt_f, const IndexT* idx_p, OutVertex* out_v) {
    (void)norm_m;
    (void)tan_f;
    for (size_t v = 0; v < nv; ++v) {
        const float* ps = pos_f + v * 3;
        const float* ns = nrm_f + v * 3;
        const float* ws = wt_f + v * 4;
        const IndexT* is = idx_p + v * 4;
        const Vector3 vp{ps[0], ps[1], ps[2]};
        const Vector3 vn{ns[0], ns[1], ns[2]};
        const float w0 = ws[0], w1 = ws[1], w2 = ws[2], w3 = ws[3];
        // Common 1-bone shortcut inside 4-bone meshes.
        if (w1 == 0.0f && w2 == 0.0f && w3 == 0.0f) {
            const uint32_t i0 = uint32_t(is[0]);
            if (valid_weight(w0) && i0 < count && valid_b[i0]) {
                const Matrix4& pm = pose_m[i0];
                const Vector3 p = pm.point(vp);
                const Vector3 n = unit((AllUniformOrtho ? pm : norm_m[i0]).vector(vn));
                if constexpr (HasTangents) {
                    const float* ts = tan_f + v * 4;
                    const Vector3 t = unit(pm.vector({ts[0], ts[1], ts[2]}));
                    write_skinned_vertex(out_v[v], p, n, {t.x, t.y, t.z, ts[3]});
                } else {
                    write_skinned_vertex_no_tan(out_v[v], p, n);
                }
            } else {
                if constexpr (HasTangents) {
                    const float* ts = tan_f + v * 4;
                    write_skinned_vertex(out_v[v], vp, vn, {ts[0], ts[1], ts[2], ts[3]});
                } else {
                    write_skinned_vertex_no_tan(out_v[v], vp, vn);
                }
            }
            continue;
        }
        // Common 2-bone shortcut inside 4-bone meshes.
        if (w2 == 0.0f && w3 == 0.0f) {
            const uint32_t i0 = uint32_t(is[0]), i1 = uint32_t(is[1]);
            const bool ok0 = valid_weight(w0) && i0 < count && valid_b[i0];
            const bool ok1 = valid_weight(w1) && i1 < count && valid_b[i1];
            if (ok0 && ok1) {
                const Matrix4& pm0 = pose_m[i0];
                const Matrix4& pm1 = pose_m[i1];
                const Vector3 p0 = pm0.point(vp), p1 = pm1.point(vp);
                const Vector3 n0 = (AllUniformOrtho ? pm0 : norm_m[i0]).vector(vn);
                const Vector3 n1 = (AllUniformOrtho ? pm1 : norm_m[i1]).vector(vn);
                const float sum = w0 + w1;
                Vector3 p{p0.x * w0 + p1.x * w1, p0.y * w0 + p1.y * w1, p0.z * w0 + p1.z * w1};
                if (std::fabs(sum - 1.0f) > 1e-6f) {
                    const float inv_sum = 1.0f / sum;
                    p = {p.x * inv_sum, p.y * inv_sum, p.z * inv_sum};
                }
                const Vector3 n = unit({n0.x * w0 + n1.x * w1, n0.y * w0 + n1.y * w1, n0.z * w0 + n1.z * w1});
                if constexpr (HasTangents) {
                    const float* ts = tan_f + v * 4;
                    const Vector3 vt{ts[0], ts[1], ts[2]};
                    const Vector3 t0 = pm0.vector(vt), t1 = pm1.vector(vt);
                    const Vector3 t = unit({t0.x * w0 + t1.x * w1, t0.y * w0 + t1.y * w1, t0.z * w0 + t1.z * w1});
                    write_skinned_vertex(out_v[v], p, n, {t.x, t.y, t.z, ts[3]});
                } else {
                    write_skinned_vertex_no_tan(out_v[v], p, n);
                }
                continue;
            }
        }
        Vector3 pos{}, normal{}, tangent{};
        Vector3 vt{};
        float tw = 0.0f;
        if constexpr (HasTangents) {
            const float* ts = tan_f + v * 4;
            vt = {ts[0], ts[1], ts[2]};
            tw = ts[3];
        }
        float sum = 0.0f;
        for (int j = 0; j < 4; ++j) {
            const float wj = ws[j];
            if (!valid_weight(wj)) continue;
            const uint32_t ij = uint32_t(is[j]);
            if (ij >= count || !valid_b[ij]) continue;
            const Matrix4& pm = pose_m[ij];
            accumulate(pos, pm.point(vp), wj);
            accumulate(normal, (AllUniformOrtho ? pm : norm_m[ij]).vector(vn), wj);
            if constexpr (HasTangents) accumulate(tangent, pm.vector(vt), wj);
            sum += wj;
        }
        if (sum == 0.0f) {
            if constexpr (HasTangents) {
                write_skinned_vertex(out_v[v], vp, vn, {vt.x, vt.y, vt.z, tw});
            } else {
                write_skinned_vertex_no_tan(out_v[v], vp, vn);
            }
        } else {
            if (std::fabs(sum - 1.0f) > 1e-6f) {
                const float inv_sum = 1.0f / sum;
                pos = {pos.x * inv_sum, pos.y * inv_sum, pos.z * inv_sum};
            }
            if constexpr (HasTangents) {
                const Vector3 t = unit(tangent);
                write_skinned_vertex(out_v[v], pos, unit(normal), {t.x, t.y, t.z, tw});
            } else {
                write_skinned_vertex_no_tan(out_v[v], pos, unit(normal));
            }
        }
    }
}

template <typename OutVertex, bool HasTangents, bool AllUniformOrtho, typename IndexT>
void dispatch_fast_dim(int dim, size_t nv, size_t count, const Matrix4* pose_m, const Matrix4* norm_m,
                       const uint8_t* valid_b, const float* pos_f, const float* nrm_f, const float* tan_f,
                       const float* wt_f, const IndexT* idx_p, OutVertex* out_v) {
#if RADICAL_SKIN_NEON
    if (dim == 2) {
        skin_fast_dim2_neon<OutVertex, HasTangents, AllUniformOrtho, IndexT>(
            nv, count, pose_m, norm_m, valid_b, pos_f, nrm_f, tan_f, wt_f, idx_p, out_v);
    } else {
        skin_fast_dim4_neon<OutVertex, HasTangents, AllUniformOrtho, IndexT>(
            nv, count, pose_m, norm_m, valid_b, pos_f, nrm_f, tan_f, wt_f, idx_p, out_v);
    }
#else
    if (dim == 2) {
        skin_fast_dim2_scalar<OutVertex, HasTangents, AllUniformOrtho, IndexT>(
            nv, count, pose_m, norm_m, valid_b, pos_f, nrm_f, tan_f, wt_f, idx_p, out_v);
    } else {
        skin_fast_dim4_scalar<OutVertex, HasTangents, AllUniformOrtho, IndexT>(
            nv, count, pose_m, norm_m, valid_b, pos_f, nrm_f, tan_f, wt_f, idx_p, out_v);
    }
#endif
}

template <typename OutVertex, bool HasTangents, typename IndexT>
void dispatch_fast_ortho(bool all_uniform_ortho, int dim, size_t nv, size_t count, const Matrix4* pose_m,
                         const Matrix4* norm_m, const uint8_t* valid_b, const float* pos_f, const float* nrm_f,
                         const float* tan_f, const float* wt_f, const IndexT* idx_p, OutVertex* out_v) {
    if (all_uniform_ortho) {
        dispatch_fast_dim<OutVertex, HasTangents, true, IndexT>(dim, nv, count, pose_m, norm_m, valid_b, pos_f, nrm_f,
                                                                tan_f, wt_f, idx_p, out_v);
    } else {
        dispatch_fast_dim<OutVertex, HasTangents, false, IndexT>(dim, nv, count, pose_m, norm_m, valid_b, pos_f, nrm_f,
                                                                 tan_f, wt_f, idx_p, out_v);
    }
}

using detail::OrthoKind;

// Pre-validate and normalize influences once per mesh revision. Preserve destination order
// across all influence counts so a chunk can stream directly into write-combined memory.
constexpr size_t kSkinChunkVerts = 512;
struct PackedSkin0 {
    float px, py, pz, nx, ny, nz;
    uint32_t dst;
    uint32_t pad;
};
static_assert(sizeof(PackedSkin0) == 32, "PackedSkin0 is 32 bytes");

struct PackedSkin1 {
    float px, py, pz, nx, ny, nz;
    uint32_t dst;
    uint32_t pad;
};
static_assert(sizeof(PackedSkin1) == 32, "PackedSkin1 is 32 bytes");

struct PackedSkin2 {
    float px, py, pz, nx, ny, nz;
    float w1;  // pre-normalized: w0 = 1.0f - w1
    uint32_t dst;
};
static_assert(sizeof(PackedSkin2) == 32, "PackedSkin2 is 32 bytes");

struct PackedSkin3 {
    float px, py, pz, nx, ny, nz;
    float w0, w1, w2;
    uint16_t b0, b1, b2, pad;
    uint32_t dst;
};
static_assert(sizeof(PackedSkin3) == 48, "PackedSkin3 is 48 bytes");

struct PackedSkin4 {
    float px, py, pz, nx, ny, nz;
    float w0, w1, w2, w3;
    uint16_t b0, b1, b2, b3;
    uint32_t dst;
    uint32_t pad;
};
static_assert(sizeof(PackedSkin4) == 56, "PackedSkin4 is 56 bytes");

struct SkinRun {
    uint32_t begin, end;  // range in the corresponding influence stream
    uint16_t b0, b1;      // shared by one- and two-bone runs
    uint8_t influences;
};

struct PackedSkin {
    uint64_t rev = 0;
    uint64_t last_use = 0;
    size_t bind_count = 0;
    size_t nv = 0;
    size_t max_bone_plus_one = 0;
    size_t approx_bytes = 0;
    bool has_tangents = false;
    std::vector<uint8_t> bone_used;
    std::vector<PackedSkin0> v0;
    std::vector<PackedSkin1> v1;
    std::vector<SkinRun> runs;
    std::vector<uint32_t> chunk_offsets;
    std::vector<PackedSkin2> v2;
    std::vector<PackedSkin3> v3;
    std::vector<PackedSkin4> v4;
    // Parallel tangent streams (populated only when has_tangents == true; xyz pre-normalized for bound vertices).
    std::vector<Vector4> t0;
    std::vector<Vector4> t1;
    std::vector<Vector4> t2;
    std::vector<Vector4> t3;
    std::vector<Vector4> t4;

    bool uses_bone(size_t i) const { return i < bone_used.size() && bone_used[i]; }
};

std::atomic<bool> g_in_skin_pose_workers{false};
std::atomic<uint64_t> g_packed_skin_worker_lookups{0};

struct PackedSkinCache {
    static constexpr size_t kMaxBytes = 8u * 1024u * 1024u;  // 8 MiB cap across live skinned meshes
    std::unordered_map<const Mesh*, std::shared_ptr<PackedSkin>> entries;
    const Mesh* last_mesh = nullptr;
    std::shared_ptr<PackedSkin> last_entry = nullptr;
    size_t total_bytes = 0;
    uint64_t tick = 0;

    void erase(const Mesh* mesh) {
        auto it = entries.find(mesh);
        if (it == entries.end()) return;
        total_bytes = (it->second->approx_bytes <= total_bytes) ? (total_bytes - it->second->approx_bytes) : 0;
        if (last_mesh == mesh) {
            last_mesh = nullptr;
            last_entry = nullptr;
        }
        entries.erase(it);
    }

    void evict_to_fit(size_t need, const Mesh* keep) {
        while (total_bytes + need > kMaxBytes && !entries.empty()) {
            const Mesh* victim = nullptr;
            uint64_t oldest = UINT64_MAX;
            for (const auto& kv : entries) {
                if (kv.first == keep) continue;
                if (kv.second->last_use < oldest) {
                    oldest = kv.second->last_use;
                    victim = kv.first;
                }
            }
            if (!victim) break;
            erase(victim);
        }
    }

    std::shared_ptr<const PackedSkin> get_or_build(const Mesh& mesh) {
        if (g_in_skin_pose_workers.load(std::memory_order_relaxed)) {
            g_packed_skin_worker_lookups.fetch_add(1, std::memory_order_relaxed);
        }
        const uint64_t rev = mesh.revision();
        const size_t bind_count = mesh.bind_poses().size();
        const size_t nv = size_t(mesh.vertex_count());
        if (bind_count == 0 || bind_count > 65535u || nv == 0) return nullptr;

        if (last_mesh == &mesh && last_entry && last_entry->rev == rev && last_entry->bind_count == bind_count) {
            last_entry->last_use = ++tick;
            return last_entry;
        }
        auto it = entries.find(&mesh);
        if (it != entries.end() && it->second->rev == rev && it->second->bind_count == bind_count) {
            it->second->last_use = ++tick;
            last_mesh = &mesh;
            last_entry = it->second;
            return last_entry;
        }
        if (it != entries.end()) erase(&mesh);

        const MeshBlob *positions = mesh.channel(0), *normals = mesh.channel(1), *tangents = mesh.channel(2);
        const MeshBlob *weights = mesh.channel(12), *indices = mesh.channel(13);
        if (!positions || !normals || !indices) return nullptr;
        if (positions->format != gfx::AttribFormat::Float32 || positions->dim != 3) return nullptr;
        if (normals->format != gfx::AttribFormat::Float32 || normals->dim != 3) return nullptr;
        const bool has_tan = (tangents && tangents->size > 0);
        if (has_tan && (tangents->format != gfx::AttribFormat::Float32 || tangents->dim != 4)) return nullptr;

        const float* pos_f = reinterpret_cast<const float*>(positions->data());
        const float* nrm_f = reinterpret_cast<const float*>(normals->data());
        const float* tan_f = has_tan ? reinterpret_cast<const float*>(tangents->data()) : nullptr;
        const int idim = indices->dim;
        const int wdim = weights ? weights->dim : 0;
        if (idim <= 0) return nullptr;
        const int n_inf = std::min(4, idim);
        const bool fast_wt = (weights && weights->format == gfx::AttribFormat::Float32 && wdim >= 1 && wdim <= 4);
        const float* wt_f = fast_wt ? reinterpret_cast<const float*>(weights->data()) : nullptr;
        const bool fast_idx_u32 =
            (indices->format == gfx::AttribFormat::UInt32 || indices->format == gfx::AttribFormat::SInt32) && idim <= 4;
        const bool fast_idx_u16 = (indices->format == gfx::AttribFormat::UInt16 && idim <= 4);
        const bool fast_idx_u8 = (indices->format == gfx::AttribFormat::UInt8 && idim <= 4);
        const uint32_t* idx_u32 = fast_idx_u32 ? reinterpret_cast<const uint32_t*>(indices->data()) : nullptr;
        const uint16_t* idx_u16 = fast_idx_u16 ? reinterpret_cast<const uint16_t*>(indices->data()) : nullptr;
        const uint8_t* idx_u8 = fast_idx_u8 ? reinterpret_cast<const uint8_t*>(indices->data()) : nullptr;

        PackedSkin ps;
        ps.rev = rev;
        ps.bind_count = bind_count;
        ps.nv = nv;
        ps.has_tangents = has_tan;
        ps.bone_used.assign(bind_count, 0);
        size_t max_bone_p1 = 0;

        uint32_t counts[5]{};
        auto add_run = [&](size_t v, uint8_t n, uint16_t b0, uint16_t b1) {
            const bool new_chunk = v % kSkinChunkVerts == 0;
            if (new_chunk) ps.chunk_offsets.push_back(uint32_t(ps.runs.size()));
            if (new_chunk || ps.runs.back().influences != n ||
                (n <= 2 && (ps.runs.back().b0 != b0 || ps.runs.back().b1 != b1))) {
                ps.runs.push_back({counts[n], counts[n], b0, b1, n});
            }
            ps.runs.back().end = ++counts[n];
        };
        for (size_t v = 0; v < nv; ++v) {
            const float* psrc = pos_f + v * 3;
            const float* nsrc = nrm_f + v * 3;
            Vector4 tval{};
            if (has_tan) {
                const float* tsrc = tan_f + v * 4;
                tval = {tsrc[0], tsrc[1], tsrc[2], tsrc[3]};
            }
            float wraw[4]{1.0f, 0.0f, 0.0f, 0.0f};
            if (fast_wt) {
                const float* ws = wt_f + v * size_t(wdim);
                wraw[0] = wraw[1] = wraw[2] = wraw[3] = 0.0f;
                for (int j = 0; j < wdim; ++j) wraw[j] = ws[j];
            } else if (weights) {
                weights->read_floats(v, wraw);
            }

            uint16_t b[4]{};
            float w[4]{};
            int nb = 0;

            auto add_inf = [&](uint32_t bi, float wj) {
                if (!valid_weight(wj) || bi >= bind_count) return;
                const uint16_t b16 = uint16_t(bi);
                for (int k = 0; k < nb; ++k) {
                    if (b[k] == b16) {
                        w[k] += wj;
                        return;
                    }
                }
                b[nb] = b16;
                w[nb] = wj;
                ++nb;
            };

            if (fast_idx_u32) {
                const uint32_t* is = idx_u32 + v * size_t(idim);
                for (int j = 0; j < n_inf; ++j) add_inf(is[j], wraw[j]);
            } else if (fast_idx_u16) {
                const uint16_t* is = idx_u16 + v * size_t(idim);
                for (int j = 0; j < n_inf; ++j) add_inf(is[j], wraw[j]);
            } else if (fast_idx_u8) {
                const uint8_t* is = idx_u8 + v * size_t(idim);
                for (int j = 0; j < n_inf; ++j) add_inf(is[j], wraw[j]);
            } else {
                float ids[4]{};
                indices->read_floats(v, ids);
                for (int j = 0; j < n_inf; ++j) {
                    if (ids[j] >= 0.0f && ids[j] < float(bind_count)) add_inf(uint32_t(ids[j]), wraw[j]);
                }
            }

            if (nb == 0) {
                add_run(v, 0, 0, 0);
                ps.v0.push_back({psrc[0], psrc[1], psrc[2], nsrc[0], nsrc[1], nsrc[2], uint32_t(v), 0u});
                if (has_tan) ps.t0.push_back(tval);
                continue;
            }

            // Sort influences by bone index ascending so identical bone pairs/triples group cleanly.
            for (int i = 1; i < nb; ++i) {
                const uint16_t bi = b[i];
                const float wi = w[i];
                int k = i - 1;
                while (k >= 0 && b[k] > bi) {
                    b[k + 1] = b[k];
                    w[k + 1] = w[k];
                    --k;
                }
                b[k + 1] = bi;
                w[k + 1] = wi;
            }
            for (int i = 0; i < nb; ++i) {
                ps.bone_used[b[i]] = 1;
                if (size_t(b[i]) + 1 > max_bone_p1) max_bone_p1 = size_t(b[i]) + 1;
            }

            // Pre-normalize source normal (and tangent xyz) once: for any bound vertex (nb >= 1),
            // scaling by positive 1/|v| preserves unit(sum w_j M_j v) identically and allows
            // orthonormal 1-bone vertices to skip per-frame rsqrt/normalization completely.
            float nx = nsrc[0], ny = nsrc[1], nz = nsrc[2];
            const float nlen2 = nx * nx + ny * ny + nz * nz;
            if (nlen2 > 0.0f && std::isfinite(nlen2) && std::fabs(nlen2 - 1.0f) > 1e-6f) {
                const float inv_n = 1.0f / std::sqrt(nlen2);
                nx *= inv_n;
                ny *= inv_n;
                nz *= inv_n;
            }
            if (has_tan) {
                const float tlen2 = tval.x * tval.x + tval.y * tval.y + tval.z * tval.z;
                if (tlen2 > 0.0f && std::isfinite(tlen2) && std::fabs(tlen2 - 1.0f) > 1e-6f) {
                    const float inv_t = 1.0f / std::sqrt(tlen2);
                    tval.x *= inv_t;
                    tval.y *= inv_t;
                    tval.z *= inv_t;
                }
            }

            add_run(v, uint8_t(nb), b[0], b[1]);
            if (nb == 1) {
                ps.v1.push_back({psrc[0], psrc[1], psrc[2], nx, ny, nz, uint32_t(v), 0u});
                if (has_tan) ps.t1.push_back(tval);
            } else if (nb == 2) {
                const float inv_sum = 1.0f / (w[0] + w[1]);
                ps.v2.push_back({psrc[0], psrc[1], psrc[2], nx, ny, nz, w[1] * inv_sum, uint32_t(v)});
                if (has_tan) ps.t2.push_back(tval);
            } else if (nb == 3) {
                const float inv_sum = 1.0f / (w[0] + w[1] + w[2]);
                const PackedSkin3 p3{psrc[0], psrc[1], psrc[2], nx, ny, nz, w[0] * inv_sum, w[1] * inv_sum,
                                     w[2] * inv_sum, b[0], b[1], b[2], 0u, uint32_t(v)};
                ps.v3.push_back(p3);
                if (has_tan) ps.t3.push_back(tval);
            } else {
                const float inv_sum = 1.0f / (w[0] + w[1] + w[2] + w[3]);
                const PackedSkin4 p4{psrc[0], psrc[1], psrc[2], nx, ny, nz, w[0] * inv_sum, w[1] * inv_sum,
                                     w[2] * inv_sum, w[3] * inv_sum, b[0], b[1], b[2], b[3], uint32_t(v), 0u};
                ps.v4.push_back(p4);
                if (has_tan) ps.t4.push_back(tval);
            }
        }

        ps.max_bone_plus_one = max_bone_p1;
        ps.bone_used.resize(max_bone_p1);

        ps.chunk_offsets.push_back(uint32_t(ps.runs.size()));
        ps.approx_bytes = ps.v0.capacity() * sizeof(PackedSkin0) + ps.v1.capacity() * sizeof(PackedSkin1) +
                          ps.runs.capacity() * sizeof(SkinRun) + ps.v2.capacity() * sizeof(PackedSkin2) +
                          ps.chunk_offsets.capacity() * sizeof(uint32_t) + ps.v3.capacity() * sizeof(PackedSkin3) +
                          ps.v4.capacity() * sizeof(PackedSkin4) + ps.bone_used.capacity() +
                          (ps.t0.capacity() + ps.t1.capacity() + ps.t2.capacity() + ps.t3.capacity() +
                           ps.t4.capacity()) * sizeof(Vector4);
        if (ps.approx_bytes > kMaxBytes) return nullptr;
        evict_to_fit(ps.approx_bytes, &mesh);
        ps.last_use = ++tick;
        total_bytes += ps.approx_bytes;
        auto [ins_it, _] = entries.emplace(&mesh, std::make_shared<PackedSkin>(std::move(ps)));
        last_mesh = &mesh;
        last_entry = ins_it->second;
        return last_entry;
    }
};

PackedSkinCache& packed_skin_cache() {
    static PackedSkinCache* c = new PackedSkinCache();  // outlives static teardown
    return *c;
}

#if RADICAL_SKIN_NEON
template <typename OutVertex, bool HasTangents = false>
inline void neon_store_packed_pn(OutVertex& dst, float32x4_t p, float32x4_t n) {
    vst1_f32(&dst.position.x, vget_low_f32(p));
    vst1_lane_f32(&dst.position.z, vget_high_f32(p), 0);
    vst1_f32(&dst.normal.x, vget_low_f32(n));
    vst1_lane_f32(&dst.normal.z, vget_high_f32(n), 0);
    if constexpr (std::is_same_v<OutVertex, SkinnedVertex> && !HasTangents) dst.tangent = {0.0f, 0.0f, 0.0f, 0.0f};
}

template <typename OutVertex>
inline void neon_store_packed_tan(OutVertex& dst, float32x4_t t, float tw) {
    (void)dst;
    (void)t;
    (void)tw;
    if constexpr (std::is_same_v<OutVertex, SkinnedVertex>) {
        vst1_f32(&dst.tangent.x, vget_low_f32(t));
        vst1_lane_f32(&dst.tangent.z, vget_high_f32(t), 0);
        dst.tangent.w = tw;
    }
}

template <int N, bool HasTangents>
inline void neon_eval_v3_ortho(const PackedSkin3* vk, const Vector4* tk, const float* m0, const float* m1,
                               const float* m2, float32x4_t pv[N], float32x4_t nv[N], float32x4_t tv[N]) {
    (void)tk;
    (void)tv;
    {
        const float32x4_t c0 = vld1q_f32(m0 + 12);
        const float32x4_t c1 = vld1q_f32(m1 + 12);
        const float32x4_t c2 = vld1q_f32(m2 + 12);
        for (int k = 0; k < N; ++k) {
            const float32x2_t w01 = vld1_f32(&vk[k].w0);
            const float32x2_t w2d = vld1_dup_f32(&vk[k].w2);
            float32x4_t c = vmulq_lane_f32(c0, w01, 0);
            c = vmlaq_lane_f32(c, c1, w01, 1);
            pv[k] = vmlaq_lane_f32(c, c2, w2d, 0);
        }
    }
    {
        const float32x4_t c0 = vld1q_f32(m0 + 0);
        const float32x4_t c1 = vld1q_f32(m1 + 0);
        const float32x4_t c2 = vld1q_f32(m2 + 0);
        for (int k = 0; k < N; ++k) {
            const float32x2_t w01 = vld1_f32(&vk[k].w0);
            const float32x2_t w2d = vld1_dup_f32(&vk[k].w2);
            float32x4_t col = vmulq_lane_f32(c0, w01, 0);
            col = vmlaq_lane_f32(col, c1, w01, 1);
            col = vmlaq_lane_f32(col, c2, w2d, 0);
            const float32x2_t v01 = vld1_f32(&vk[k].px);
            const float32x2_t v23 = vld1_f32(&vk[k].pz);
            pv[k] = vmlaq_lane_f32(pv[k], col, v01, 0);
            nv[k] = vmulq_lane_f32(col, v23, 1);
            if constexpr (HasTangents) {
                const float32x2_t t01 = vld1_f32(&tk[k].x);
                tv[k] = vmulq_lane_f32(col, t01, 0);
            }
        }
    }
    {
        const float32x4_t c0 = vld1q_f32(m0 + 4);
        const float32x4_t c1 = vld1q_f32(m1 + 4);
        const float32x4_t c2 = vld1q_f32(m2 + 4);
        for (int k = 0; k < N; ++k) {
            const float32x2_t w01 = vld1_f32(&vk[k].w0);
            const float32x2_t w2d = vld1_dup_f32(&vk[k].w2);
            float32x4_t col = vmulq_lane_f32(c0, w01, 0);
            col = vmlaq_lane_f32(col, c1, w01, 1);
            col = vmlaq_lane_f32(col, c2, w2d, 0);
            const float32x2_t v01 = vld1_f32(&vk[k].px);
            const float32x2_t v45 = vld1_f32(&vk[k].ny);
            pv[k] = vmlaq_lane_f32(pv[k], col, v01, 1);
            nv[k] = vmlaq_lane_f32(nv[k], col, v45, 0);
            if constexpr (HasTangents) {
                const float32x2_t t01 = vld1_f32(&tk[k].x);
                tv[k] = vmlaq_lane_f32(tv[k], col, t01, 1);
            }
        }
    }
    {
        const float32x4_t c0 = vld1q_f32(m0 + 8);
        const float32x4_t c1 = vld1q_f32(m1 + 8);
        const float32x4_t c2 = vld1q_f32(m2 + 8);
        for (int k = 0; k < N; ++k) {
            const float32x2_t w01 = vld1_f32(&vk[k].w0);
            const float32x2_t w2d = vld1_dup_f32(&vk[k].w2);
            float32x4_t col = vmulq_lane_f32(c0, w01, 0);
            col = vmlaq_lane_f32(col, c1, w01, 1);
            col = vmlaq_lane_f32(col, c2, w2d, 0);
            const float32x2_t v23 = vld1_f32(&vk[k].pz);
            const float32x2_t v45 = vld1_f32(&vk[k].ny);
            pv[k] = vmlaq_lane_f32(pv[k], col, v23, 0);
            nv[k] = vmlaq_lane_f32(nv[k], col, v45, 1);
            if constexpr (HasTangents) {
                const float32x2_t t23 = vld1_f32(&tk[k].z);
                tv[k] = vmlaq_lane_f32(tv[k], col, t23, 0);
            }
        }
    }
}

template <int N, bool HasTangents>
inline void neon_eval_v3_general(const PackedSkin3* vk, const Vector4* tk, const float* m0, const float* m1,
                                 const float* m2, const float* nm0, const float* nm1, const float* nm2,
                                 float32x4_t pv[N], float32x4_t nv[N], float32x4_t tv[N]) {
    (void)tk;
    (void)tv;
    auto accum_pos = [&](const float* m, int bone_slot) {
        const float32x4_t c0 = vld1q_f32(m + 0);
        const float32x4_t c1 = vld1q_f32(m + 4);
        const float32x4_t c2 = vld1q_f32(m + 8);
        const float32x4_t c3 = vld1q_f32(m + 12);
        for (int k = 0; k < N; ++k) {
            const float32x2_t v01 = vld1_f32(&vk[k].px);
            const float32x2_t v23 = vld1_f32(&vk[k].pz);
            const float32x4_t tp =
                vmlaq_lane_f32(vmlaq_lane_f32(vmlaq_lane_f32(c3, c0, v01, 0), c1, v01, 1), c2, v23, 0);
            if (bone_slot == 0) {
                const float32x2_t w01 = vld1_f32(&vk[k].w0);
                pv[k] = vmulq_lane_f32(tp, w01, 0);
            } else if (bone_slot == 1) {
                const float32x2_t w01 = vld1_f32(&vk[k].w0);
                pv[k] = vmlaq_lane_f32(pv[k], tp, w01, 1);
            } else {
                const float32x2_t w2d = vld1_dup_f32(&vk[k].w2);
                pv[k] = vmlaq_lane_f32(pv[k], tp, w2d, 0);
            }
            if constexpr (HasTangents) {
                const float32x2_t t01 = vld1_f32(&tk[k].x);
                const float32x2_t t23 = vld1_f32(&tk[k].z);
                const float32x4_t tt = vmlaq_lane_f32(vmlaq_lane_f32(vmulq_lane_f32(c0, t01, 0), c1, t01, 1), c2, t23, 0);
                if (bone_slot == 0) {
                    const float32x2_t w01 = vld1_f32(&vk[k].w0);
                    tv[k] = vmulq_lane_f32(tt, w01, 0);
                } else if (bone_slot == 1) {
                    const float32x2_t w01 = vld1_f32(&vk[k].w0);
                    tv[k] = vmlaq_lane_f32(tv[k], tt, w01, 1);
                } else {
                    const float32x2_t w2d = vld1_dup_f32(&vk[k].w2);
                    tv[k] = vmlaq_lane_f32(tv[k], tt, w2d, 0);
                }
            }
        }
    };
    accum_pos(m0, 0);
    accum_pos(m1, 1);
    accum_pos(m2, 2);

    auto accum_nrm = [&](const float* nm, int bone_slot) {
        const float32x4_t c0 = vld1q_f32(nm + 0);
        const float32x4_t c1 = vld1q_f32(nm + 4);
        const float32x4_t c2 = vld1q_f32(nm + 8);
        for (int k = 0; k < N; ++k) {
            const float32x2_t v23 = vld1_f32(&vk[k].pz);
            const float32x2_t v45 = vld1_f32(&vk[k].ny);
            const float32x4_t tn = vmlaq_lane_f32(vmlaq_lane_f32(vmulq_lane_f32(c0, v23, 1), c1, v45, 0), c2, v45, 1);
            if (bone_slot == 0) {
                const float32x2_t w01 = vld1_f32(&vk[k].w0);
                nv[k] = vmulq_lane_f32(tn, w01, 0);
            } else if (bone_slot == 1) {
                const float32x2_t w01 = vld1_f32(&vk[k].w0);
                nv[k] = vmlaq_lane_f32(nv[k], tn, w01, 1);
            } else {
                const float32x2_t w2d = vld1_dup_f32(&vk[k].w2);
                nv[k] = vmlaq_lane_f32(nv[k], tn, w2d, 0);
            }
        }
    };
    accum_nrm(nm0, 0);
    accum_nrm(nm1, 1);
    accum_nrm(nm2, 2);
}

template <int N, bool HasTangents>
inline void neon_eval_v4_ortho(const PackedSkin4* vk, const Vector4* tk, const float* m0, const float* m1,
                               const float* m2, const float* m3, float32x4_t pv[N], float32x4_t nv[N],
                               float32x4_t tv[N]) {
    (void)tk;
    (void)tv;
    {
        const float32x4_t c0 = vld1q_f32(m0 + 12);
        const float32x4_t c1 = vld1q_f32(m1 + 12);
        const float32x4_t c2 = vld1q_f32(m2 + 12);
        const float32x4_t c3 = vld1q_f32(m3 + 12);
        for (int k = 0; k < N; ++k) {
            const float32x2_t w01 = vld1_f32(&vk[k].w0);
            const float32x2_t w23 = vld1_f32(&vk[k].w2);
            float32x4_t c = vmulq_lane_f32(c0, w01, 0);
            c = vmlaq_lane_f32(c, c1, w01, 1);
            c = vmlaq_lane_f32(c, c2, w23, 0);
            pv[k] = vmlaq_lane_f32(c, c3, w23, 1);
        }
    }
    {
        const float32x4_t c0 = vld1q_f32(m0 + 0);
        const float32x4_t c1 = vld1q_f32(m1 + 0);
        const float32x4_t c2 = vld1q_f32(m2 + 0);
        const float32x4_t c3 = vld1q_f32(m3 + 0);
        for (int k = 0; k < N; ++k) {
            const float32x2_t w01 = vld1_f32(&vk[k].w0);
            const float32x2_t w23 = vld1_f32(&vk[k].w2);
            float32x4_t col = vmulq_lane_f32(c0, w01, 0);
            col = vmlaq_lane_f32(col, c1, w01, 1);
            col = vmlaq_lane_f32(col, c2, w23, 0);
            col = vmlaq_lane_f32(col, c3, w23, 1);
            const float32x2_t v01 = vld1_f32(&vk[k].px);
            const float32x2_t v23 = vld1_f32(&vk[k].pz);
            pv[k] = vmlaq_lane_f32(pv[k], col, v01, 0);
            nv[k] = vmulq_lane_f32(col, v23, 1);
            if constexpr (HasTangents) {
                const float32x2_t t01 = vld1_f32(&tk[k].x);
                tv[k] = vmulq_lane_f32(col, t01, 0);
            }
        }
    }
    {
        const float32x4_t c0 = vld1q_f32(m0 + 4);
        const float32x4_t c1 = vld1q_f32(m1 + 4);
        const float32x4_t c2 = vld1q_f32(m2 + 4);
        const float32x4_t c3 = vld1q_f32(m3 + 4);
        for (int k = 0; k < N; ++k) {
            const float32x2_t w01 = vld1_f32(&vk[k].w0);
            const float32x2_t w23 = vld1_f32(&vk[k].w2);
            float32x4_t col = vmulq_lane_f32(c0, w01, 0);
            col = vmlaq_lane_f32(col, c1, w01, 1);
            col = vmlaq_lane_f32(col, c2, w23, 0);
            col = vmlaq_lane_f32(col, c3, w23, 1);
            const float32x2_t v01 = vld1_f32(&vk[k].px);
            const float32x2_t v45 = vld1_f32(&vk[k].ny);
            pv[k] = vmlaq_lane_f32(pv[k], col, v01, 1);
            nv[k] = vmlaq_lane_f32(nv[k], col, v45, 0);
            if constexpr (HasTangents) {
                const float32x2_t t01 = vld1_f32(&tk[k].x);
                tv[k] = vmlaq_lane_f32(tv[k], col, t01, 1);
            }
        }
    }
    {
        const float32x4_t c0 = vld1q_f32(m0 + 8);
        const float32x4_t c1 = vld1q_f32(m1 + 8);
        const float32x4_t c2 = vld1q_f32(m2 + 8);
        const float32x4_t c3 = vld1q_f32(m3 + 8);
        for (int k = 0; k < N; ++k) {
            const float32x2_t w01 = vld1_f32(&vk[k].w0);
            const float32x2_t w23 = vld1_f32(&vk[k].w2);
            float32x4_t col = vmulq_lane_f32(c0, w01, 0);
            col = vmlaq_lane_f32(col, c1, w01, 1);
            col = vmlaq_lane_f32(col, c2, w23, 0);
            col = vmlaq_lane_f32(col, c3, w23, 1);
            const float32x2_t v23 = vld1_f32(&vk[k].pz);
            const float32x2_t v45 = vld1_f32(&vk[k].ny);
            pv[k] = vmlaq_lane_f32(pv[k], col, v23, 0);
            nv[k] = vmlaq_lane_f32(nv[k], col, v45, 1);
            if constexpr (HasTangents) {
                const float32x2_t t23 = vld1_f32(&tk[k].z);
                tv[k] = vmlaq_lane_f32(tv[k], col, t23, 0);
            }
        }
    }
}

template <int N, bool HasTangents>
inline void neon_eval_v4_general(const PackedSkin4* vk, const Vector4* tk, const float* m0, const float* m1,
                                 const float* m2, const float* m3, const float* nm0, const float* nm1,
                                 const float* nm2, const float* nm3, float32x4_t pv[N], float32x4_t nv[N],
                                 float32x4_t tv[N]) {
    (void)tk;
    (void)tv;
    auto accum_pos = [&](const float* m, int bone_slot) {
        const float32x4_t c0 = vld1q_f32(m + 0);
        const float32x4_t c1 = vld1q_f32(m + 4);
        const float32x4_t c2 = vld1q_f32(m + 8);
        const float32x4_t c3 = vld1q_f32(m + 12);
        for (int k = 0; k < N; ++k) {
            const float32x2_t v01 = vld1_f32(&vk[k].px);
            const float32x2_t v23 = vld1_f32(&vk[k].pz);
            const float32x4_t tp =
                vmlaq_lane_f32(vmlaq_lane_f32(vmlaq_lane_f32(c3, c0, v01, 0), c1, v01, 1), c2, v23, 0);
            if (bone_slot == 0) {
                const float32x2_t w01 = vld1_f32(&vk[k].w0);
                pv[k] = vmulq_lane_f32(tp, w01, 0);
            } else if (bone_slot == 1) {
                const float32x2_t w01 = vld1_f32(&vk[k].w0);
                pv[k] = vmlaq_lane_f32(pv[k], tp, w01, 1);
            } else if (bone_slot == 2) {
                const float32x2_t w23 = vld1_f32(&vk[k].w2);
                pv[k] = vmlaq_lane_f32(pv[k], tp, w23, 0);
            } else {
                const float32x2_t w23 = vld1_f32(&vk[k].w2);
                pv[k] = vmlaq_lane_f32(pv[k], tp, w23, 1);
            }
            if constexpr (HasTangents) {
                const float32x2_t t01 = vld1_f32(&tk[k].x);
                const float32x2_t t23 = vld1_f32(&tk[k].z);
                const float32x4_t tt = vmlaq_lane_f32(vmlaq_lane_f32(vmulq_lane_f32(c0, t01, 0), c1, t01, 1), c2, t23, 0);
                if (bone_slot == 0) {
                    const float32x2_t w01 = vld1_f32(&vk[k].w0);
                    tv[k] = vmulq_lane_f32(tt, w01, 0);
                } else if (bone_slot == 1) {
                    const float32x2_t w01 = vld1_f32(&vk[k].w0);
                    tv[k] = vmlaq_lane_f32(tv[k], tt, w01, 1);
                } else if (bone_slot == 2) {
                    const float32x2_t w23 = vld1_f32(&vk[k].w2);
                    tv[k] = vmlaq_lane_f32(tv[k], tt, w23, 0);
                } else {
                    const float32x2_t w23 = vld1_f32(&vk[k].w2);
                    tv[k] = vmlaq_lane_f32(tv[k], tt, w23, 1);
                }
            }
        }
    };
    accum_pos(m0, 0);
    accum_pos(m1, 1);
    accum_pos(m2, 2);
    accum_pos(m3, 3);

    auto accum_nrm = [&](const float* nm, int bone_slot) {
        const float32x4_t c0 = vld1q_f32(nm + 0);
        const float32x4_t c1 = vld1q_f32(nm + 4);
        const float32x4_t c2 = vld1q_f32(nm + 8);
        for (int k = 0; k < N; ++k) {
            const float32x2_t v23 = vld1_f32(&vk[k].pz);
            const float32x2_t v45 = vld1_f32(&vk[k].ny);
            const float32x4_t tn = vmlaq_lane_f32(vmlaq_lane_f32(vmulq_lane_f32(c0, v23, 1), c1, v45, 0), c2, v45, 1);
            if (bone_slot == 0) {
                const float32x2_t w01 = vld1_f32(&vk[k].w0);
                nv[k] = vmulq_lane_f32(tn, w01, 0);
            } else if (bone_slot == 1) {
                const float32x2_t w01 = vld1_f32(&vk[k].w0);
                nv[k] = vmlaq_lane_f32(nv[k], tn, w01, 1);
            } else if (bone_slot == 2) {
                const float32x2_t w23 = vld1_f32(&vk[k].w2);
                nv[k] = vmlaq_lane_f32(nv[k], tn, w23, 0);
            } else {
                const float32x2_t w23 = vld1_f32(&vk[k].w2);
                nv[k] = vmlaq_lane_f32(nv[k], tn, w23, 1);
            }
        }
    };
    accum_nrm(nm0, 0);
    accum_nrm(nm1, 1);
    accum_nrm(nm2, 2);
    accum_nrm(nm3, 3);
}

template <typename OutVertex, bool AllUniformOrtho, bool HasTangents>
void skin_packed_neon(const PackedSkin& ps, uint32_t first, uint32_t last, OrthoKind ortho, float inv_scale,
                      const Matrix4* pose_m, const Matrix4* norm_m, OutVertex* out_v) {
    (void)ortho;
    (void)inv_scale;
    (void)norm_m;
    const Matrix4* ap = pose_m;
    for (uint32_t ri = first; ri < last; ++ri) {
        const SkinRun& run = ps.runs[ri];
        // 0-bone vertices: copy raw source position, normal (and tangent) unchanged.
        if (run.influences == 0) {
            for (size_t i = run.begin; i < run.end; ++i) {
                const PackedSkin0& v = ps.v0[i];
                if constexpr (HasTangents) {
                    write_skinned_vertex(out_v[v.dst], {v.px, v.py, v.pz}, {v.nx, v.ny, v.nz}, ps.t0[i]);
                } else {
                    write_skinned_vertex_no_tan(out_v[v.dst], {v.px, v.py, v.pz}, {v.nx, v.ny, v.nz});
                }
            }
        }

        // 1-bone vertices grouped by bone index: load bone matrix ONCE per run.
        if (run.influences == 1) {
            const PackedSkin1* v1 = ps.v1.data();
            const Vector4* t1 = HasTangents ? ps.t1.data() : nullptr;
            if constexpr (AllUniformOrtho) {
                const bool unit_scale = (ortho == OrthoKind::Orthonormal);
                const float* mp = ap[run.b0].m;
                const float32x4_t c0 = vld1q_f32(mp + 0);
                const float32x4_t c1 = vld1q_f32(mp + 4);
                const float32x4_t c2 = vld1q_f32(mp + 8);
                const float32x4_t c3 = vld1q_f32(mp + 12);
                const float32x4_t nc0 = unit_scale ? c0 : vmulq_n_f32(c0, inv_scale);
                const float32x4_t nc1 = unit_scale ? c1 : vmulq_n_f32(c1, inv_scale);
                const float32x4_t nc2 = unit_scale ? c2 : vmulq_n_f32(c2, inv_scale);
                uint32_t i = run.begin;
                const uint32_t end = run.end;
                for (; i + 1 < end; i += 2) {
                    const PackedSkin1& a = v1[i];
                    const PackedSkin1& b = v1[i + 1];
                    const float32x2_t a01 = vld1_f32(&a.px);
                    const float32x2_t a23 = vld1_f32(&a.pz);
                    const float32x2_t a45 = vld1_f32(&a.ny);
                    const float32x2_t b01 = vld1_f32(&b.px);
                    const float32x2_t b23 = vld1_f32(&b.pz);
                    const float32x2_t b45 = vld1_f32(&b.ny);
                    float32x4_t pa = vmlaq_lane_f32(c3, c0, a01, 0);
                    float32x4_t pb = vmlaq_lane_f32(c3, c0, b01, 0);
                    float32x4_t na = vmulq_lane_f32(nc0, a23, 1);
                    float32x4_t nbv = vmulq_lane_f32(nc0, b23, 1);
                    pa = vmlaq_lane_f32(pa, c1, a01, 1);
                    pb = vmlaq_lane_f32(pb, c1, b01, 1);
                    na = vmlaq_lane_f32(na, nc1, a45, 0);
                    nbv = vmlaq_lane_f32(nbv, nc1, b45, 0);
                    pa = vmlaq_lane_f32(pa, c2, a23, 0);
                    pb = vmlaq_lane_f32(pb, c2, b23, 0);
                    na = vmlaq_lane_f32(na, nc2, a45, 1);
                    nbv = vmlaq_lane_f32(nbv, nc2, b45, 1);
                    // Orthonormal/uniform-ortho rotated unit normal & tangent are already unit length: zero rsqrt!
                    neon_store_packed_pn<OutVertex, HasTangents>(out_v[a.dst], pa, na);
                    if constexpr (HasTangents) {
                        const Vector4& ta_s = t1[i];
                        const Vector4& tb_s = t1[i + 1];
                        const float32x2_t ta01 = vld1_f32(&ta_s.x), ta23 = vld1_f32(&ta_s.z);
                        const float32x2_t tb01 = vld1_f32(&tb_s.x), tb23 = vld1_f32(&tb_s.z);
                        float32x4_t ta = vmulq_lane_f32(nc0, ta01, 0);
                        float32x4_t tb = vmulq_lane_f32(nc0, tb01, 0);
                        ta = vmlaq_lane_f32(ta, nc1, ta01, 1);
                        tb = vmlaq_lane_f32(tb, nc1, tb01, 1);
                        ta = vmlaq_lane_f32(ta, nc2, ta23, 0);
                        tb = vmlaq_lane_f32(tb, nc2, tb23, 0);
                        neon_store_packed_tan(out_v[a.dst], ta, ta_s.w);
                        neon_store_packed_pn<OutVertex, true>(out_v[b.dst], pb, nbv);
                        neon_store_packed_tan(out_v[b.dst], tb, tb_s.w);
                    } else {
                        neon_store_packed_pn<OutVertex, false>(out_v[b.dst], pb, nbv);
                    }
                }
                if (i < end) {
                    const PackedSkin1& a = v1[i];
                    const float32x2_t a01 = vld1_f32(&a.px);
                    const float32x2_t a23 = vld1_f32(&a.pz);
                    const float32x2_t a45 = vld1_f32(&a.ny);
                    float32x4_t pa = vmlaq_lane_f32(c3, c0, a01, 0);
                    float32x4_t na = vmulq_lane_f32(nc0, a23, 1);
                    pa = vmlaq_lane_f32(pa, c1, a01, 1);
                    na = vmlaq_lane_f32(na, nc1, a45, 0);
                    pa = vmlaq_lane_f32(pa, c2, a23, 0);
                    na = vmlaq_lane_f32(na, nc2, a45, 1);
                    neon_store_packed_pn<OutVertex, HasTangents>(out_v[a.dst], pa, na);
                    if constexpr (HasTangents) {
                        const Vector4& ta_s = t1[i];
                        const float32x2_t ta01 = vld1_f32(&ta_s.x), ta23 = vld1_f32(&ta_s.z);
                        float32x4_t ta = vmulq_lane_f32(nc0, ta01, 0);
                        ta = vmlaq_lane_f32(ta, nc1, ta01, 1);
                        ta = vmlaq_lane_f32(ta, nc2, ta23, 0);
                        neon_store_packed_tan(out_v[a.dst], ta, ta_s.w);
                    }
                }
            } else {
                const float* mp = ap[run.b0].m;
                const float* nm = norm_m[run.b0].m;
                const float32x4_t c0 = vld1q_f32(mp + 0), c1 = vld1q_f32(mp + 4);
                const float32x4_t c2 = vld1q_f32(mp + 8), c3 = vld1q_f32(mp + 12);
                const float32x4_t nc0 = vld1q_f32(nm + 0), nc1 = vld1q_f32(nm + 4), nc2 = vld1q_f32(nm + 8);
                uint32_t i = run.begin;
                const uint32_t end = run.end;
                for (; i + 3 < end; i += 4) {
                    float32x4_t pv[4], nv[4], tv[4];
                    float tw[4];
                    uint32_t dsts[4];
                    for (int k = 0; k < 4; ++k) {
                        const uint32_t idx = i + uint32_t(k);
                        const PackedSkin1& a = v1[idx];
                        dsts[k] = a.dst;
                        const float32x2_t a01 = vld1_f32(&a.px), a23 = vld1_f32(&a.pz), a45 = vld1_f32(&a.ny);
                        float32x4_t p = vmlaq_lane_f32(c3, c0, a01, 0);
                        float32x4_t n = vmulq_lane_f32(nc0, a23, 1);
                        p = vmlaq_lane_f32(p, c1, a01, 1);
                        n = vmlaq_lane_f32(n, nc1, a45, 0);
                        p = vmlaq_lane_f32(p, c2, a23, 0);
                        n = vmlaq_lane_f32(n, nc2, a45, 1);
                        pv[k] = p;
                        nv[k] = n;
                        if constexpr (HasTangents) {
                            const Vector4& ts = t1[idx];
                            const float32x2_t t01 = vld1_f32(&ts.x), t23 = vld1_f32(&ts.z);
                            tv[k] = vmlaq_lane_f32(vmlaq_lane_f32(vmulq_lane_f32(c0, t01, 0), c1, t01, 1), c2, t23, 0);
                            tw[k] = ts.w;
                        }
                    }
                    neon_unit3_x4(nv[0], nv[1], nv[2], nv[3]);
                    if constexpr (HasTangents) neon_unit3_x4(tv[0], tv[1], tv[2], tv[3]);
                    for (int k = 0; k < 4; ++k) {
                        neon_store_packed_pn<OutVertex, HasTangents>(out_v[dsts[k]], pv[k], nv[k]);
                        if constexpr (HasTangents) neon_store_packed_tan(out_v[dsts[k]], tv[k], tw[k]);
                    }
                }
                for (; i < end; ++i) {
                    const PackedSkin1& a = v1[i];
                    const float32x2_t a01 = vld1_f32(&a.px), a23 = vld1_f32(&a.pz), a45 = vld1_f32(&a.ny);
                    float32x4_t p = vmlaq_lane_f32(c3, c0, a01, 0);
                    float32x4_t n = vmulq_lane_f32(nc0, a23, 1);
                    p = vmlaq_lane_f32(p, c1, a01, 1);
                    n = vmlaq_lane_f32(n, nc1, a45, 0);
                    p = vmlaq_lane_f32(p, c2, a23, 0);
                    n = vmlaq_lane_f32(n, nc2, a45, 1);
                    neon_store_packed_pn<OutVertex, HasTangents>(out_v[a.dst], p, neon_unit3_z0(n));
                    if constexpr (HasTangents) {
                        const Vector4& ts = t1[i];
                        const float32x2_t t01 = vld1_f32(&ts.x), t23 = vld1_f32(&ts.z);
                        const float32x4_t t =
                            vmlaq_lane_f32(vmlaq_lane_f32(vmulq_lane_f32(c0, t01, 0), c1, t01, 1), c2, t23, 0);
                        neon_store_packed_tan(out_v[a.dst], neon_unit3_z0(t), ts.w);
                    }
                }
            }
        }

        // 2-bone vertices grouped by (b0, b1) pair: hoist M0 and dM = M1 - M0 once per pair,
        // blend column-by-column in-register (zero matrix loads per vertex), and batch-normalize 4 normals/tangents.
        if (run.influences == 2) {
            const PackedSkin2* v2 = ps.v2.data();
            const Vector4* t2 = HasTangents ? ps.t2.data() : nullptr;
            if constexpr (AllUniformOrtho) {
                const float* m0 = ap[run.b0].m;
                const float* m1 = ap[run.b1].m;
                const float32x4_t a0 = vld1q_f32(m0 + 0), d0 = vsubq_f32(vld1q_f32(m1 + 0), a0);
                const float32x4_t a1 = vld1q_f32(m0 + 4), d1 = vsubq_f32(vld1q_f32(m1 + 4), a1);
                const float32x4_t a2 = vld1q_f32(m0 + 8), d2 = vsubq_f32(vld1q_f32(m1 + 8), a2);
                const float32x4_t a3 = vld1q_f32(m0 + 12), d3 = vsubq_f32(vld1q_f32(m1 + 12), a3);
                uint32_t i = run.begin;
                const uint32_t end = run.end;
                for (; i + 3 < end; i += 4) {
                    float32x4_t pv[4], nv[4], tv[4];
                    float tw[4];
                    uint32_t dsts[4];
                    for (int k = 0; k < 4; ++k) {
                        const uint32_t idx = i + uint32_t(k);
                        const PackedSkin2& v = v2[idx];
                        dsts[k] = v.dst;
                        const float w1 = v.w1;
                        const float32x2_t v01 = vld1_f32(&v.px), v23 = vld1_f32(&v.pz), v45 = vld1_f32(&v.ny);
                        float32x2_t t01{}, t23{};
                        if constexpr (HasTangents) {
                            t01 = vld1_f32(&t2[idx].x);
                            t23 = vld1_f32(&t2[idx].z);
                            tw[k] = t2[idx].w;
                        }
                        float32x4_t p = vmlaq_n_f32(a3, d3, w1);
                        float32x4_t col = vmlaq_n_f32(a0, d0, w1);
                        p = vmlaq_lane_f32(p, col, v01, 0);
                        float32x4_t n = vmulq_lane_f32(col, v23, 1);
                        float32x4_t t{};
                        if constexpr (HasTangents) t = vmulq_lane_f32(col, t01, 0);
                        col = vmlaq_n_f32(a1, d1, w1);
                        p = vmlaq_lane_f32(p, col, v01, 1);
                        n = vmlaq_lane_f32(n, col, v45, 0);
                        if constexpr (HasTangents) t = vmlaq_lane_f32(t, col, t01, 1);
                        col = vmlaq_n_f32(a2, d2, w1);
                        p = vmlaq_lane_f32(p, col, v23, 0);
                        n = vmlaq_lane_f32(n, col, v45, 1);
                        if constexpr (HasTangents) tv[k] = vmlaq_lane_f32(t, col, t23, 0);
                        pv[k] = p;
                        nv[k] = n;
                    }
                    neon_unit3_x4(nv[0], nv[1], nv[2], nv[3]);
                    if constexpr (HasTangents) neon_unit3_x4(tv[0], tv[1], tv[2], tv[3]);
                    for (int k = 0; k < 4; ++k) {
                        neon_store_packed_pn<OutVertex, HasTangents>(out_v[dsts[k]], pv[k], nv[k]);
                        if constexpr (HasTangents) neon_store_packed_tan(out_v[dsts[k]], tv[k], tw[k]);
                    }
                }
                for (; i < end; ++i) {
                    const PackedSkin2& v = v2[i];
                    const float w1 = v.w1;
                    const float32x2_t v01 = vld1_f32(&v.px), v23 = vld1_f32(&v.pz), v45 = vld1_f32(&v.ny);
                    float32x2_t t01{}, t23{};
                    if constexpr (HasTangents) {
                        t01 = vld1_f32(&t2[i].x);
                        t23 = vld1_f32(&t2[i].z);
                    }
                    float32x4_t p = vmlaq_n_f32(a3, d3, w1);
                    float32x4_t col = vmlaq_n_f32(a0, d0, w1);
                    p = vmlaq_lane_f32(p, col, v01, 0);
                    float32x4_t n = vmulq_lane_f32(col, v23, 1);
                    float32x4_t t{};
                    if constexpr (HasTangents) t = vmulq_lane_f32(col, t01, 0);
                    col = vmlaq_n_f32(a1, d1, w1);
                    p = vmlaq_lane_f32(p, col, v01, 1);
                    n = vmlaq_lane_f32(n, col, v45, 0);
                    if constexpr (HasTangents) t = vmlaq_lane_f32(t, col, t01, 1);
                    col = vmlaq_n_f32(a2, d2, w1);
                    p = vmlaq_lane_f32(p, col, v23, 0);
                    n = vmlaq_lane_f32(n, col, v45, 1);
                    if constexpr (HasTangents) t = vmlaq_lane_f32(t, col, t23, 0);
                    neon_store_packed_pn<OutVertex, HasTangents>(out_v[v.dst], p, neon_unit3_z0(n));
                    if constexpr (HasTangents) neon_store_packed_tan(out_v[v.dst], neon_unit3_z0(t), t2[i].w);
                }
            } else {
                const float* m0 = ap[run.b0].m;
                const float* m1 = ap[run.b1].m;
                const float* nm0 = norm_m[run.b0].m;
                const float* nm1 = norm_m[run.b1].m;
                uint32_t i = run.begin;
                const uint32_t end = run.end;
                for (; i + 3 < end; i += 4) {
                    float32x4_t pv[4], nv[4], tv[4];
                    float tw[4];
                    uint32_t dsts[4];
                    for (int k = 0; k < 4; ++k) {
                        const uint32_t idx = i + uint32_t(k);
                        const PackedSkin2& v = v2[idx];
                        dsts[k] = v.dst;
                        const float w1 = v.w1, w0 = 1.0f - w1;
                        const float32x2_t v01 = vld1_f32(&v.px), v23 = vld1_f32(&v.pz), v45 = vld1_f32(&v.ny);
                        const float32x4_t p0 = vmlaq_lane_f32(
                            vmlaq_lane_f32(vmlaq_lane_f32(vld1q_f32(m0 + 12), vld1q_f32(m0 + 0), v01, 0),
                                           vld1q_f32(m0 + 4), v01, 1),
                            vld1q_f32(m0 + 8), v23, 0);
                        const float32x4_t p1 = vmlaq_lane_f32(
                            vmlaq_lane_f32(vmlaq_lane_f32(vld1q_f32(m1 + 12), vld1q_f32(m1 + 0), v01, 0),
                                           vld1q_f32(m1 + 4), v01, 1),
                            vld1q_f32(m1 + 8), v23, 0);
                        const float32x4_t p = vmlaq_n_f32(vmulq_n_f32(p0, w0), p1, w1);
                        const float32x4_t n0 = vmlaq_lane_f32(
                            vmlaq_lane_f32(vmulq_lane_f32(vld1q_f32(nm0 + 0), v23, 1), vld1q_f32(nm0 + 4), v45, 0),
                            vld1q_f32(nm0 + 8), v45, 1);
                        const float32x4_t n1 = vmlaq_lane_f32(
                            vmlaq_lane_f32(vmulq_lane_f32(vld1q_f32(nm1 + 0), v23, 1), vld1q_f32(nm1 + 4), v45, 0),
                            vld1q_f32(nm1 + 8), v45, 1);
                        pv[k] = p;
                        nv[k] = vmlaq_n_f32(vmulq_n_f32(n0, w0), n1, w1);
                        if constexpr (HasTangents) {
                            const Vector4& ts = t2[idx];
                            const float32x2_t t01 = vld1_f32(&ts.x), t23 = vld1_f32(&ts.z);
                            const float32x4_t t0v = vmlaq_lane_f32(
                                vmlaq_lane_f32(vmulq_lane_f32(vld1q_f32(m0 + 0), t01, 0), vld1q_f32(m0 + 4), t01, 1),
                                vld1q_f32(m0 + 8), t23, 0);
                            const float32x4_t t1v = vmlaq_lane_f32(
                                vmlaq_lane_f32(vmulq_lane_f32(vld1q_f32(m1 + 0), t01, 0), vld1q_f32(m1 + 4), t01, 1),
                                vld1q_f32(m1 + 8), t23, 0);
                            tv[k] = vmlaq_n_f32(vmulq_n_f32(t0v, w0), t1v, w1);
                            tw[k] = ts.w;
                        }
                    }
                    neon_unit3_x4(nv[0], nv[1], nv[2], nv[3]);
                    if constexpr (HasTangents) neon_unit3_x4(tv[0], tv[1], tv[2], tv[3]);
                    for (int k = 0; k < 4; ++k) {
                        neon_store_packed_pn<OutVertex, HasTangents>(out_v[dsts[k]], pv[k], nv[k]);
                        if constexpr (HasTangents) neon_store_packed_tan(out_v[dsts[k]], tv[k], tw[k]);
                    }
                }
                for (; i < end; ++i) {
                    const PackedSkin2& v = v2[i];
                    const float w1 = v.w1, w0 = 1.0f - w1;
                    const float32x2_t v01 = vld1_f32(&v.px), v23 = vld1_f32(&v.pz), v45 = vld1_f32(&v.ny);
                    const float32x4_t p0 = vmlaq_lane_f32(
                        vmlaq_lane_f32(vmlaq_lane_f32(vld1q_f32(m0 + 12), vld1q_f32(m0 + 0), v01, 0),
                                       vld1q_f32(m0 + 4), v01, 1),
                        vld1q_f32(m0 + 8), v23, 0);
                    const float32x4_t p1 = vmlaq_lane_f32(
                        vmlaq_lane_f32(vmlaq_lane_f32(vld1q_f32(m1 + 12), vld1q_f32(m1 + 0), v01, 0),
                                       vld1q_f32(m1 + 4), v01, 1),
                        vld1q_f32(m1 + 8), v23, 0);
                    const float32x4_t p = vmlaq_n_f32(vmulq_n_f32(p0, w0), p1, w1);
                    const float32x4_t n0 = vmlaq_lane_f32(
                        vmlaq_lane_f32(vmulq_lane_f32(vld1q_f32(nm0 + 0), v23, 1), vld1q_f32(nm0 + 4), v45, 0),
                        vld1q_f32(nm0 + 8), v45, 1);
                    const float32x4_t n1 = vmlaq_lane_f32(
                        vmlaq_lane_f32(vmulq_lane_f32(vld1q_f32(nm1 + 0), v23, 1), vld1q_f32(nm1 + 4), v45, 0),
                        vld1q_f32(nm1 + 8), v45, 1);
                    neon_store_packed_pn<OutVertex, HasTangents>(out_v[v.dst], p, neon_unit3_z0(vmlaq_n_f32(vmulq_n_f32(n0, w0), n1, w1)));
                    if constexpr (HasTangents) {
                        const Vector4& ts = t2[i];
                        const float32x2_t t01 = vld1_f32(&ts.x), t23 = vld1_f32(&ts.z);
                        const float32x4_t t0v = vmlaq_lane_f32(
                            vmlaq_lane_f32(vmulq_lane_f32(vld1q_f32(m0 + 0), t01, 0), vld1q_f32(m0 + 4), t01, 1),
                            vld1q_f32(m0 + 8), t23, 0);
                        const float32x4_t t1v = vmlaq_lane_f32(
                            vmlaq_lane_f32(vmulq_lane_f32(vld1q_f32(m1 + 0), t01, 0), vld1q_f32(m1 + 4), t01, 1),
                            vld1q_f32(m1 + 8), t23, 0);
                        neon_store_packed_tan(out_v[v.dst], neon_unit3_z0(vmlaq_n_f32(vmulq_n_f32(t0v, w0), t1v, w1)),
                                              ts.w);
                    }
                }
            }
        }

        // 3-bone vertices: process contiguous bone-triple runs, hoisting
        // bone matrix loads across 4-vertex (2-vertex with tangents) chunks with bit-equivalent ops.
        if (run.influences == 3) {
            const PackedSkin3* v3 = ps.v3.data();
            const Vector4* t3 = HasTangents ? ps.t3.data() : nullptr;
            const size_t n3 = run.end;
            size_t r = run.begin;
            while (r < n3) {
                const uint16_t b0 = v3[r].b0, b1 = v3[r].b1, b2 = v3[r].b2;
                size_t end = r + 1;
                while (end < n3 && v3[end].b0 == b0 && v3[end].b1 == b1 && v3[end].b2 == b2) ++end;
                const float* m0 = ap[b0].m;
                const float* m1 = ap[b1].m;
                const float* m2 = ap[b2].m;
                const float* nm0 = AllUniformOrtho ? nullptr : norm_m[b0].m;
                const float* nm1 = AllUniformOrtho ? nullptr : norm_m[b1].m;
                const float* nm2 = AllUniformOrtho ? nullptr : norm_m[b2].m;
                (void)nm0;
                (void)nm1;
                (void)nm2;
                size_t i = r;
                if constexpr (!HasTangents) {
                    for (; i + 3 < end; i += 4) {
                        float32x4_t pv[4], nv[4], tv[4];
                        if constexpr (AllUniformOrtho) {
                            neon_eval_v3_ortho<4, false>(v3 + i, nullptr, m0, m1, m2, pv, nv, tv);
                        } else {
                            neon_eval_v3_general<4, false>(v3 + i, nullptr, m0, m1, m2, nm0, nm1, nm2, pv, nv, tv);
                        }
                        neon_unit3_x4(nv[0], nv[1], nv[2], nv[3]);
                        for (int k = 0; k < 4; ++k)
                            neon_store_packed_pn<OutVertex, false>(out_v[v3[i + k].dst], pv[k], nv[k]);
                    }
                } else {
                    for (; i + 3 < end; i += 4) {
                        float32x4_t pv0[2], nv0[2], tv0[2];
                        if constexpr (AllUniformOrtho) {
                            neon_eval_v3_ortho<2, true>(v3 + i, t3 + i, m0, m1, m2, pv0, nv0, tv0);
                        } else {
                            neon_eval_v3_general<2, true>(v3 + i, t3 + i, m0, m1, m2, nm0, nm1, nm2, pv0, nv0, tv0);
                        }
                        const uint32_t d0 = v3[i + 0].dst, d1 = v3[i + 1].dst;
                        float32x4_t pv1[2], nv1[2], tv1[2];
                        if constexpr (AllUniformOrtho) {
                            neon_eval_v3_ortho<2, true>(v3 + i + 2, t3 + i + 2, m0, m1, m2, pv1, nv1, tv1);
                        } else {
                            neon_eval_v3_general<2, true>(v3 + i + 2, t3 + i + 2, m0, m1, m2, nm0, nm1, nm2, pv1, nv1, tv1);
                        }
                        const uint32_t d2 = v3[i + 2].dst, d3 = v3[i + 3].dst;
                        neon_unit3_x4(nv0[0], nv0[1], nv1[0], nv1[1]);
                        neon_unit3_x4(tv0[0], tv0[1], tv1[0], tv1[1]);
                        neon_store_packed_pn<OutVertex, true>(out_v[d0], pv0[0], nv0[0]);
                        neon_store_packed_tan(out_v[d0], tv0[0], t3[i + 0].w);
                        neon_store_packed_pn<OutVertex, true>(out_v[d1], pv0[1], nv0[1]);
                        neon_store_packed_tan(out_v[d1], tv0[1], t3[i + 1].w);
                        neon_store_packed_pn<OutVertex, true>(out_v[d2], pv1[0], nv1[0]);
                        neon_store_packed_tan(out_v[d2], tv1[0], t3[i + 2].w);
                        neon_store_packed_pn<OutVertex, true>(out_v[d3], pv1[1], nv1[1]);
                        neon_store_packed_tan(out_v[d3], tv1[1], t3[i + 3].w);
                    }
                }
                if (i + 1 < end) {
                    float32x4_t pv[2], nv[2], tv[2];
                    if constexpr (AllUniformOrtho) {
                        neon_eval_v3_ortho<2, HasTangents>(v3 + i, HasTangents ? t3 + i : nullptr, m0, m1, m2, pv, nv, tv);
                    } else {
                        neon_eval_v3_general<2, HasTangents>(v3 + i, HasTangents ? t3 + i : nullptr, m0, m1, m2, nm0, nm1,
                                                             nm2, pv, nv, tv);
                    }
                    for (int k = 0; k < 2; ++k) {
                        const uint32_t dst = v3[i + size_t(k)].dst;
                        neon_store_packed_pn<OutVertex, HasTangents>(out_v[dst], pv[k], neon_unit3_z0(nv[k]));
                        if constexpr (HasTangents) {
                            neon_store_packed_tan(out_v[dst], neon_unit3_z0(tv[k]), t3[i + size_t(k)].w);
                        }
                    }
                    i += 2;
                }
                if (i < end) {
                    float32x4_t pv[1], nv[1], tv[1];
                    if constexpr (AllUniformOrtho) {
                        neon_eval_v3_ortho<1, HasTangents>(v3 + i, HasTangents ? t3 + i : nullptr, m0, m1, m2, pv, nv, tv);
                    } else {
                        neon_eval_v3_general<1, HasTangents>(v3 + i, HasTangents ? t3 + i : nullptr, m0, m1, m2, nm0, nm1,
                                                             nm2, pv, nv, tv);
                    }
                    const uint32_t dst = v3[i].dst;
                    neon_store_packed_pn<OutVertex, HasTangents>(out_v[dst], pv[0], neon_unit3_z0(nv[0]));
                    if constexpr (HasTangents) neon_store_packed_tan(out_v[dst], neon_unit3_z0(tv[0]), t3[i].w);
                }
                r = end;
            }
        }

        // 4-bone vertices: process contiguous bone-quad runs, hoisting
        // bone matrix loads across 4-vertex (2-vertex with tangents) chunks with bit-equivalent ops.
        if (run.influences == 4) {
            const PackedSkin4* v4 = ps.v4.data();
            const Vector4* t4 = HasTangents ? ps.t4.data() : nullptr;
            const size_t n4 = run.end;
            size_t r = run.begin;
            while (r < n4) {
                const uint16_t b0 = v4[r].b0, b1 = v4[r].b1, b2 = v4[r].b2, b3 = v4[r].b3;
                size_t end = r + 1;
                while (end < n4 && v4[end].b0 == b0 && v4[end].b1 == b1 && v4[end].b2 == b2 && v4[end].b3 == b3) ++end;
                const float* m0 = ap[b0].m;
                const float* m1 = ap[b1].m;
                const float* m2 = ap[b2].m;
                const float* m3 = ap[b3].m;
                const float* nm0 = AllUniformOrtho ? nullptr : norm_m[b0].m;
                const float* nm1 = AllUniformOrtho ? nullptr : norm_m[b1].m;
                const float* nm2 = AllUniformOrtho ? nullptr : norm_m[b2].m;
                const float* nm3 = AllUniformOrtho ? nullptr : norm_m[b3].m;
                (void)nm0;
                (void)nm1;
                (void)nm2;
                (void)nm3;
                size_t i = r;
                if constexpr (!HasTangents) {
                    for (; i + 3 < end; i += 4) {
                        float32x4_t pv[4], nv[4], tv[4];
                        if constexpr (AllUniformOrtho) {
                            neon_eval_v4_ortho<4, false>(v4 + i, nullptr, m0, m1, m2, m3, pv, nv, tv);
                        } else {
                            neon_eval_v4_general<4, false>(v4 + i, nullptr, m0, m1, m2, m3, nm0, nm1, nm2, nm3, pv, nv, tv);
                        }
                        neon_unit3_x4(nv[0], nv[1], nv[2], nv[3]);
                        for (int k = 0; k < 4; ++k)
                            neon_store_packed_pn<OutVertex, false>(out_v[v4[i + k].dst], pv[k], nv[k]);
                    }
                } else {
                    for (; i + 3 < end; i += 4) {
                        float32x4_t pv0[2], nv0[2], tv0[2];
                        if constexpr (AllUniformOrtho) {
                            neon_eval_v4_ortho<2, true>(v4 + i, t4 + i, m0, m1, m2, m3, pv0, nv0, tv0);
                        } else {
                            neon_eval_v4_general<2, true>(v4 + i, t4 + i, m0, m1, m2, m3, nm0, nm1, nm2, nm3, pv0, nv0, tv0);
                        }
                        const uint32_t d0 = v4[i + 0].dst, d1 = v4[i + 1].dst;
                        float32x4_t pv1[2], nv1[2], tv1[2];
                        if constexpr (AllUniformOrtho) {
                            neon_eval_v4_ortho<2, true>(v4 + i + 2, t4 + i + 2, m0, m1, m2, m3, pv1, nv1, tv1);
                        } else {
                            neon_eval_v4_general<2, true>(v4 + i + 2, t4 + i + 2, m0, m1, m2, m3, nm0, nm1, nm2, nm3, pv1,
                                                          nv1, tv1);
                        }
                        const uint32_t d2 = v4[i + 2].dst, d3 = v4[i + 3].dst;
                        neon_unit3_x4(nv0[0], nv0[1], nv1[0], nv1[1]);
                        neon_unit3_x4(tv0[0], tv0[1], tv1[0], tv1[1]);
                        neon_store_packed_pn<OutVertex, true>(out_v[d0], pv0[0], nv0[0]);
                        neon_store_packed_tan(out_v[d0], tv0[0], t4[i + 0].w);
                        neon_store_packed_pn<OutVertex, true>(out_v[d1], pv0[1], nv0[1]);
                        neon_store_packed_tan(out_v[d1], tv0[1], t4[i + 1].w);
                        neon_store_packed_pn<OutVertex, true>(out_v[d2], pv1[0], nv1[0]);
                        neon_store_packed_tan(out_v[d2], tv1[0], t4[i + 2].w);
                        neon_store_packed_pn<OutVertex, true>(out_v[d3], pv1[1], nv1[1]);
                        neon_store_packed_tan(out_v[d3], tv1[1], t4[i + 3].w);
                    }
                }
                if (i + 1 < end) {
                    float32x4_t pv[2], nv[2], tv[2];
                    if constexpr (AllUniformOrtho) {
                        neon_eval_v4_ortho<2, HasTangents>(v4 + i, HasTangents ? t4 + i : nullptr, m0, m1, m2, m3, pv, nv,
                                                           tv);
                    } else {
                        neon_eval_v4_general<2, HasTangents>(v4 + i, HasTangents ? t4 + i : nullptr, m0, m1, m2, m3, nm0,
                                                             nm1, nm2, nm3, pv, nv, tv);
                    }
                    for (int k = 0; k < 2; ++k) {
                        const uint32_t dst = v4[i + size_t(k)].dst;
                        neon_store_packed_pn<OutVertex, HasTangents>(out_v[dst], pv[k], neon_unit3_z0(nv[k]));
                        if constexpr (HasTangents) {
                            neon_store_packed_tan(out_v[dst], neon_unit3_z0(tv[k]), t4[i + size_t(k)].w);
                        }
                    }
                    i += 2;
                }
                if (i < end) {
                    float32x4_t pv[1], nv[1], tv[1];
                    if constexpr (AllUniformOrtho) {
                        neon_eval_v4_ortho<1, HasTangents>(v4 + i, HasTangents ? t4 + i : nullptr, m0, m1, m2, m3, pv, nv,
                                                           tv);
                    } else {
                        neon_eval_v4_general<1, HasTangents>(v4 + i, HasTangents ? t4 + i : nullptr, m0, m1, m2, m3, nm0,
                                                             nm1, nm2, nm3, pv, nv, tv);
                    }
                    const uint32_t dst = v4[i].dst;
                    neon_store_packed_pn<OutVertex, HasTangents>(out_v[dst], pv[0], neon_unit3_z0(nv[0]));
                    if constexpr (HasTangents) neon_store_packed_tan(out_v[dst], neon_unit3_z0(tv[0]), t4[i].w);
                }
                r = end;
            }
        }
    }
}
#else
template <typename OutVertex, bool AllUniformOrtho, bool HasTangents>
void skin_packed_scalar(const PackedSkin& ps, uint32_t first, uint32_t last, OrthoKind ortho, float inv_scale,
                        const Matrix4* pose_m, const Matrix4* norm_m, OutVertex* out_v) {
    (void)ortho;
    (void)inv_scale;
    (void)norm_m;
    for (uint32_t ri = first; ri < last; ++ri) {
        const SkinRun& run = ps.runs[ri];
        if (run.influences == 0) {
            for (size_t i = run.begin; i < run.end; ++i) {
                const PackedSkin0& v = ps.v0[i];
                if constexpr (HasTangents) {
                    write_skinned_vertex(out_v[v.dst], {v.px, v.py, v.pz}, {v.nx, v.ny, v.nz}, ps.t0[i]);
                } else {
                    write_skinned_vertex_no_tan(out_v[v.dst], {v.px, v.py, v.pz}, {v.nx, v.ny, v.nz});
                }
            }
        }

        if (run.influences == 1) {
            const PackedSkin1* v1 = ps.v1.data();
            const Vector4* t1 = HasTangents ? ps.t1.data() : nullptr;
            if constexpr (AllUniformOrtho) {
                const bool unit_scale = (ortho == OrthoKind::Orthonormal);
                const float* m = pose_m[run.b0].m;
                const float m0 = m[0], m1 = m[1], m2 = m[2];
                const float m4 = m[4], m5 = m[5], m6 = m[6];
                const float m8 = m[8], m9 = m[9], m10 = m[10];
                const float m12 = m[12], m13 = m[13], m14 = m[14];
                const float n0 = unit_scale ? m0 : m0 * inv_scale;
                const float n1 = unit_scale ? m1 : m1 * inv_scale;
                const float n2 = unit_scale ? m2 : m2 * inv_scale;
                const float n4 = unit_scale ? m4 : m4 * inv_scale;
                const float n5 = unit_scale ? m5 : m5 * inv_scale;
                const float n6 = unit_scale ? m6 : m6 * inv_scale;
                const float n8 = unit_scale ? m8 : m8 * inv_scale;
                const float n9 = unit_scale ? m9 : m9 * inv_scale;
                const float n10 = unit_scale ? m10 : m10 * inv_scale;
                for (uint32_t i = run.begin; i < run.end; ++i) {
                    const PackedSkin1& v = v1[i];
                    const Vector3 p{m0 * v.px + m4 * v.py + m8 * v.pz + m12,
                                    m1 * v.px + m5 * v.py + m9 * v.pz + m13,
                                    m2 * v.px + m6 * v.py + m10 * v.pz + m14};
                    const Vector3 n{n0 * v.nx + n4 * v.ny + n8 * v.nz,
                                    n1 * v.nx + n5 * v.ny + n9 * v.nz,
                                    n2 * v.nx + n6 * v.ny + n10 * v.nz};
                    if constexpr (HasTangents) {
                        const Vector4& ts = t1[i];
                        const Vector4 t{n0 * ts.x + n4 * ts.y + n8 * ts.z,
                                        n1 * ts.x + n5 * ts.y + n9 * ts.z,
                                        n2 * ts.x + n6 * ts.y + n10 * ts.z, ts.w};
                        write_skinned_vertex(out_v[v.dst], p, n, t);
                    } else {
                        write_skinned_vertex_no_tan(out_v[v.dst], p, n);
                    }
                }
            } else {
                const Matrix4& pm = pose_m[run.b0];
                const Matrix4& nm = norm_m[run.b0];
                for (uint32_t i = run.begin; i < run.end; ++i) {
                    const PackedSkin1& v = v1[i];
                    const Vector3 p = pm.point({v.px, v.py, v.pz});
                    const Vector3 n = unit(nm.vector({v.nx, v.ny, v.nz}));
                    if constexpr (HasTangents) {
                        const Vector4& ts = t1[i];
                        const Vector3 td = unit(pm.vector({ts.x, ts.y, ts.z}));
                        write_skinned_vertex(out_v[v.dst], p, n, {td.x, td.y, td.z, ts.w});
                    } else {
                        write_skinned_vertex_no_tan(out_v[v.dst], p, n);
                    }
                }
            }
        }

        if (run.influences == 2) {
            const PackedSkin2* v2 = ps.v2.data();
            const Vector4* t2 = HasTangents ? ps.t2.data() : nullptr;
            if constexpr (AllUniformOrtho) {
                const float* a = pose_m[run.b0].m;
                const float* b = pose_m[run.b1].m;
                const float d0 = b[0] - a[0], d1 = b[1] - a[1], d2 = b[2] - a[2];
                const float d4 = b[4] - a[4], d5 = b[5] - a[5], d6 = b[6] - a[6];
                const float d8 = b[8] - a[8], d9 = b[9] - a[9], d10 = b[10] - a[10];
                const float d12 = b[12] - a[12], d13 = b[13] - a[13], d14 = b[14] - a[14];
                for (uint32_t i = run.begin; i < run.end; ++i) {
                    const PackedSkin2& v = v2[i];
                    const float w1 = v.w1;
                    const float c0 = a[0] + w1 * d0, c1 = a[1] + w1 * d1, c2 = a[2] + w1 * d2;
                    const float c4 = a[4] + w1 * d4, c5 = a[5] + w1 * d5, c6 = a[6] + w1 * d6;
                    const float c8 = a[8] + w1 * d8, c9 = a[9] + w1 * d9, c10 = a[10] + w1 * d10;
                    const float c12 = a[12] + w1 * d12, c13 = a[13] + w1 * d13, c14 = a[14] + w1 * d14;
                    const Vector3 p{c0 * v.px + c4 * v.py + c8 * v.pz + c12,
                                    c1 * v.px + c5 * v.py + c9 * v.pz + c13,
                                    c2 * v.px + c6 * v.py + c10 * v.pz + c14};
                    const Vector3 n = unit({c0 * v.nx + c4 * v.ny + c8 * v.nz,
                                            c1 * v.nx + c5 * v.ny + c9 * v.nz,
                                            c2 * v.nx + c6 * v.ny + c10 * v.nz});
                    if constexpr (HasTangents) {
                        const Vector4& ts = t2[i];
                        const Vector3 td = unit({c0 * ts.x + c4 * ts.y + c8 * ts.z,
                                                 c1 * ts.x + c5 * ts.y + c9 * ts.z,
                                                 c2 * ts.x + c6 * ts.y + c10 * ts.z});
                        write_skinned_vertex(out_v[v.dst], p, n, {td.x, td.y, td.z, ts.w});
                    } else {
                        write_skinned_vertex_no_tan(out_v[v.dst], p, n);
                    }
                }
            } else {
                const Matrix4& pm0 = pose_m[run.b0];
                const Matrix4& pm1 = pose_m[run.b1];
                const Matrix4& nm0 = norm_m[run.b0];
                const Matrix4& nm1 = norm_m[run.b1];
                for (uint32_t i = run.begin; i < run.end; ++i) {
                    const PackedSkin2& v = v2[i];
                    const float w1 = v.w1, w0 = 1.0f - w1;
                    const Vector3 vp{v.px, v.py, v.pz}, vn{v.nx, v.ny, v.nz};
                    const Vector3 p0 = pm0.point(vp), p1 = pm1.point(vp);
                    const Vector3 n0 = nm0.vector(vn), n1 = nm1.vector(vn);
                    const Vector3 p{p0.x * w0 + p1.x * w1, p0.y * w0 + p1.y * w1, p0.z * w0 + p1.z * w1};
                    const Vector3 n = unit({n0.x * w0 + n1.x * w1, n0.y * w0 + n1.y * w1, n0.z * w0 + n1.z * w1});
                    if constexpr (HasTangents) {
                        const Vector4& ts = t2[i];
                        const Vector3 vt{ts.x, ts.y, ts.z};
                        const Vector3 t0v = pm0.vector(vt), t1v = pm1.vector(vt);
                        const Vector3 td = unit({t0v.x * w0 + t1v.x * w1, t0v.y * w0 + t1v.y * w1,
                                                 t0v.z * w0 + t1v.z * w1});
                        write_skinned_vertex(out_v[v.dst], p, n, {td.x, td.y, td.z, ts.w});
                    } else {
                        write_skinned_vertex_no_tan(out_v[v.dst], p, n);
                    }
                }
            }
        }

        if (run.influences == 3) {
            for (size_t i = run.begin; i < run.end; ++i) {
                const PackedSkin3& v = ps.v3[i];
                const Vector3 vp{v.px, v.py, v.pz}, vn{v.nx, v.ny, v.nz};
                if constexpr (AllUniformOrtho) {
                    const float* m0 = pose_m[v.b0].m;
                    const float* m1 = pose_m[v.b1].m;
                    const float* m2 = pose_m[v.b2].m;
                    const float w0 = v.w0, w1 = v.w1, w2 = v.w2;
                    const float c0 = m0[0] * w0 + m1[0] * w1 + m2[0] * w2;
                    const float c1 = m0[1] * w0 + m1[1] * w1 + m2[1] * w2;
                    const float c2 = m0[2] * w0 + m1[2] * w1 + m2[2] * w2;
                    const float c4 = m0[4] * w0 + m1[4] * w1 + m2[4] * w2;
                    const float c5 = m0[5] * w0 + m1[5] * w1 + m2[5] * w2;
                    const float c6 = m0[6] * w0 + m1[6] * w1 + m2[6] * w2;
                    const float c8 = m0[8] * w0 + m1[8] * w1 + m2[8] * w2;
                    const float c9 = m0[9] * w0 + m1[9] * w1 + m2[9] * w2;
                    const float c10 = m0[10] * w0 + m1[10] * w1 + m2[10] * w2;
                    const float c12 = m0[12] * w0 + m1[12] * w1 + m2[12] * w2;
                    const float c13 = m0[13] * w0 + m1[13] * w1 + m2[13] * w2;
                    const float c14 = m0[14] * w0 + m1[14] * w1 + m2[14] * w2;
                    const Vector3 p{c0 * vp.x + c4 * vp.y + c8 * vp.z + c12,
                                    c1 * vp.x + c5 * vp.y + c9 * vp.z + c13,
                                    c2 * vp.x + c6 * vp.y + c10 * vp.z + c14};
                    const Vector3 n = unit({c0 * vn.x + c4 * vn.y + c8 * vn.z,
                                            c1 * vn.x + c5 * vn.y + c9 * vn.z,
                                            c2 * vn.x + c6 * vn.y + c10 * vn.z});
                    if constexpr (HasTangents) {
                        const Vector4& ts = ps.t3[i];
                        const Vector3 td = unit({c0 * ts.x + c4 * ts.y + c8 * ts.z,
                                                 c1 * ts.x + c5 * ts.y + c9 * ts.z,
                                                 c2 * ts.x + c6 * ts.y + c10 * ts.z});
                        write_skinned_vertex(out_v[v.dst], p, n, {td.x, td.y, td.z, ts.w});
                    } else {
                        write_skinned_vertex_no_tan(out_v[v.dst], p, n);
                    }
                } else {
                    const Vector3 p0 = pose_m[v.b0].point(vp), p1 = pose_m[v.b1].point(vp), p2 = pose_m[v.b2].point(vp);
                    const Vector3 n0 = norm_m[v.b0].vector(vn), n1 = norm_m[v.b1].vector(vn), n2 = norm_m[v.b2].vector(vn);
                    const Vector3 p{p0.x * v.w0 + p1.x * v.w1 + p2.x * v.w2, p0.y * v.w0 + p1.y * v.w1 + p2.y * v.w2,
                                    p0.z * v.w0 + p1.z * v.w1 + p2.z * v.w2};
                    const Vector3 n = unit({n0.x * v.w0 + n1.x * v.w1 + n2.x * v.w2, n0.y * v.w0 + n1.y * v.w1 + n2.y * v.w2,
                                            n0.z * v.w0 + n1.z * v.w1 + n2.z * v.w2});
                    if constexpr (HasTangents) {
                        const Vector4& ts = ps.t3[i];
                        const Vector3 vt{ts.x, ts.y, ts.z};
                        const Vector3 t0v = pose_m[v.b0].vector(vt), t1v = pose_m[v.b1].vector(vt), t2v = pose_m[v.b2].vector(vt);
                        const Vector3 td = unit({t0v.x * v.w0 + t1v.x * v.w1 + t2v.x * v.w2,
                                                 t0v.y * v.w0 + t1v.y * v.w1 + t2v.y * v.w2,
                                                 t0v.z * v.w0 + t1v.z * v.w1 + t2v.z * v.w2});
                        write_skinned_vertex(out_v[v.dst], p, n, {td.x, td.y, td.z, ts.w});
                    } else {
                        write_skinned_vertex_no_tan(out_v[v.dst], p, n);
                    }
                }
            }
        }

        if (run.influences == 4) {
            for (size_t i = run.begin; i < run.end; ++i) {
                const PackedSkin4& v = ps.v4[i];
                const Vector3 vp{v.px, v.py, v.pz}, vn{v.nx, v.ny, v.nz};
                if constexpr (AllUniformOrtho) {
                    const float* m0 = pose_m[v.b0].m;
                    const float* m1 = pose_m[v.b1].m;
                    const float* m2 = pose_m[v.b2].m;
                    const float* m3 = pose_m[v.b3].m;
                    const float w0 = v.w0, w1 = v.w1, w2 = v.w2, w3 = v.w3;
                    const float c0 = m0[0] * w0 + m1[0] * w1 + m2[0] * w2 + m3[0] * w3;
                    const float c1 = m0[1] * w0 + m1[1] * w1 + m2[1] * w2 + m3[1] * w3;
                    const float c2 = m0[2] * w0 + m1[2] * w1 + m2[2] * w2 + m3[2] * w3;
                    const float c4 = m0[4] * w0 + m1[4] * w1 + m2[4] * w2 + m3[4] * w3;
                    const float c5 = m0[5] * w0 + m1[5] * w1 + m2[5] * w2 + m3[5] * w3;
                    const float c6 = m0[6] * w0 + m1[6] * w1 + m2[6] * w2 + m3[6] * w3;
                    const float c8 = m0[8] * w0 + m1[8] * w1 + m2[8] * w2 + m3[8] * w3;
                    const float c9 = m0[9] * w0 + m1[9] * w1 + m2[9] * w2 + m3[9] * w3;
                    const float c10 = m0[10] * w0 + m1[10] * w1 + m2[10] * w2 + m3[10] * w3;
                    const float c12 = m0[12] * w0 + m1[12] * w1 + m2[12] * w2 + m3[12] * w3;
                    const float c13 = m0[13] * w0 + m1[13] * w1 + m2[13] * w2 + m3[13] * w3;
                    const float c14 = m0[14] * w0 + m1[14] * w1 + m2[14] * w2 + m3[14] * w3;
                    const Vector3 p{c0 * vp.x + c4 * vp.y + c8 * vp.z + c12,
                                    c1 * vp.x + c5 * vp.y + c9 * vp.z + c13,
                                    c2 * vp.x + c6 * vp.y + c10 * vp.z + c14};
                    const Vector3 n = unit({c0 * vn.x + c4 * vn.y + c8 * vn.z,
                                            c1 * vn.x + c5 * vn.y + c9 * vn.z,
                                            c2 * vn.x + c6 * vn.y + c10 * vn.z});
                    if constexpr (HasTangents) {
                        const Vector4& ts = ps.t4[i];
                        const Vector3 td = unit({c0 * ts.x + c4 * ts.y + c8 * ts.z,
                                                 c1 * ts.x + c5 * ts.y + c9 * ts.z,
                                                 c2 * ts.x + c6 * ts.y + c10 * ts.z});
                        write_skinned_vertex(out_v[v.dst], p, n, {td.x, td.y, td.z, ts.w});
                    } else {
                        write_skinned_vertex_no_tan(out_v[v.dst], p, n);
                    }
                } else {
                    const Vector3 p0 = pose_m[v.b0].point(vp), p1 = pose_m[v.b1].point(vp);
                    const Vector3 p2 = pose_m[v.b2].point(vp), p3 = pose_m[v.b3].point(vp);
                    const Vector3 n0 = norm_m[v.b0].vector(vn), n1 = norm_m[v.b1].vector(vn);
                    const Vector3 n2 = norm_m[v.b2].vector(vn), n3 = norm_m[v.b3].vector(vn);
                    const Vector3 p{p0.x * v.w0 + p1.x * v.w1 + p2.x * v.w2 + p3.x * v.w3,
                                    p0.y * v.w0 + p1.y * v.w1 + p2.y * v.w2 + p3.y * v.w3,
                                    p0.z * v.w0 + p1.z * v.w1 + p2.z * v.w2 + p3.z * v.w3};
                    const Vector3 n = unit({n0.x * v.w0 + n1.x * v.w1 + n2.x * v.w2 + n3.x * v.w3,
                                            n0.y * v.w0 + n1.y * v.w1 + n2.y * v.w2 + n3.y * v.w3,
                                            n0.z * v.w0 + n1.z * v.w1 + n2.z * v.w2 + n3.z * v.w3});
                    if constexpr (HasTangents) {
                        const Vector4& ts = ps.t4[i];
                        const Vector3 vt{ts.x, ts.y, ts.z};
                        const Vector3 t0v = pose_m[v.b0].vector(vt), t1v = pose_m[v.b1].vector(vt);
                        const Vector3 t2v = pose_m[v.b2].vector(vt), t3v = pose_m[v.b3].vector(vt);
                        const Vector3 td = unit({t0v.x * v.w0 + t1v.x * v.w1 + t2v.x * v.w2 + t3v.x * v.w3,
                                                 t0v.y * v.w0 + t1v.y * v.w1 + t2v.y * v.w2 + t3v.y * v.w3,
                                                 t0v.z * v.w0 + t1v.z * v.w1 + t2v.z * v.w2 + t3v.z * v.w3});
                        write_skinned_vertex(out_v[v.dst], p, n, {td.x, td.y, td.z, ts.w});
                    } else {
                        write_skinned_vertex_no_tan(out_v[v.dst], p, n);
                    }
                }
            }
        }
    }
}
#endif

inline bool is_affine_row3(const float* m) {
    return std::fabs(m[3]) <= 1e-6f && std::fabs(m[7]) <= 1e-6f && std::fabs(m[11]) <= 1e-6f &&
           std::fabs(m[15] - 1.0f) <= 1e-5f;
}

// Checks whether every valid bone pose is affine + uniform-orthogonal with a shared positive scale.
// If so, returns Orthonormal (ref_s2 ~= 1) or UniformOrtho (with `out_inv_scale = 1/sqrt(ref_s2)`)
// without touching `norm_mats`. Otherwise computes inverse-transpose 3x3 normal matrices (with row 3
// zeroed for zero-mask NEON normalization) into `norm_mats` and returns General.
OrthoKind prepare_normal_matrices(const SkinBonePoses& poses, std::vector<Matrix4>& norm_mats, float& out_inv_scale) {
    const size_t count = poses.poses.size();
    float ref_s2 = 1.0f;
    bool has_ref = false;
    bool all_uniform_ortho = true;
    for (size_t i = 0; i < count; ++i) {
        if (!poses.valid[i]) continue;
        const float* m = poses.poses[i].m;
        if (!((poses.all_affine_row3 || is_affine_row3(m)) && is_uniform_orthogonal_3x3(m, ref_s2, has_ref))) {
            all_uniform_ortho = false;
            break;
        }
    }
    if (all_uniform_ortho) {
        if (!has_ref || std::fabs(ref_s2 - 1.0f) <= 1e-4f) {
            out_inv_scale = 1.0f;
            return OrthoKind::Orthonormal;
        }
        out_inv_scale = 1.0f / std::sqrt(ref_s2);
        return OrthoKind::UniformOrtho;
    }

    out_inv_scale = 1.0f;
    // Storage is sized on the render thread before dispatch.
    for (size_t i = 0; i < count; ++i) {
        if (!poses.valid[i]) continue;
        const float* m = poses.poses[i].m;
        Matrix4& nm = norm_mats[i];
        nm = {};
        if (poses.all_affine_row3 || is_affine_row3(m)) {
            float bone_s2 = 1.0f;
            bool bone_has_ref = false;
            if (is_uniform_orthogonal_3x3(m, bone_s2, bone_has_ref)) {
                if (std::fabs(bone_s2 - 1.0f) <= 1e-4f) {
                    nm = poses.poses[i];
                    nm.m[3] = nm.m[7] = nm.m[11] = 0.0f;
                } else {
                    const float inv_s2 = 1.0f / bone_s2;
                    nm.m[0] = m[0] * inv_s2; nm.m[1] = m[1] * inv_s2; nm.m[2] = m[2] * inv_s2;
                    nm.m[4] = m[4] * inv_s2; nm.m[5] = m[5] * inv_s2; nm.m[6] = m[6] * inv_s2;
                    nm.m[8] = m[8] * inv_s2; nm.m[9] = m[9] * inv_s2; nm.m[10] = m[10] * inv_s2;
                }
            } else {
                const float c00 = m[5] * m[10] - m[9] * m[6];
                const float c01 = -(m[1] * m[10] - m[9] * m[2]);
                const float c02 = m[1] * m[6] - m[5] * m[2];
                const float det = m[0] * c00 + m[4] * c01 + m[8] * c02;
                if (det != 0.0f) {
                    const float inv = 1.0f / det;
                    // Transpose of upper 3x3 inverse stored into nm (column-major):
                    nm.m[0] = c00 * inv;
                    nm.m[4] = c01 * inv;
                    nm.m[8] = c02 * inv;
                    nm.m[1] = -(m[4] * m[10] - m[8] * m[6]) * inv;
                    nm.m[5] = (m[0] * m[10] - m[8] * m[2]) * inv;
                    nm.m[9] = -(m[0] * m[6] - m[4] * m[2]) * inv;
                    nm.m[2] = (m[4] * m[9] - m[8] * m[5]) * inv;
                    nm.m[6] = -(m[0] * m[9] - m[8] * m[1]) * inv;
                    nm.m[10] = (m[0] * m[5] - m[4] * m[1]) * inv;
                } else {
                    nm = Matrix4::identity();
                }
            }
        } else {
            const Matrix4 inv = poses.poses[i].inverse();
            for (int r = 0; r < 3; ++r)
                for (int c = 0; c < 3; ++c) nm.at(r, c) = inv.at(c, r);
        }
    }
    return OrthoKind::General;
}

// Retain the cache entry while later mesh preparation can evict it. Only the render
// thread changes ownership or resizes these arrays.
struct PreparedSkin {
    std::shared_ptr<const PackedSkin> packed;
    std::vector<Matrix4> normals;
    const Matrix4* normal_data;
#if RADICAL_SKIN_NEON
    std::vector<Matrix4> affine;
#endif
    const Matrix4* poses;
    OrthoKind ortho;
    float inv_scale;
    uint8_t* output;
    void (*execute)(const PreparedSkin&, uint32_t, uint32_t);
};

template <typename OutVertex, bool Uniform, bool Tangents>
void skin_runs(const PreparedSkin& job, uint32_t first, uint32_t end) {
    const PackedSkin& ps = *job.packed;
    auto* dst = reinterpret_cast<OutVertex*>(job.output);
    const Matrix4* normals = Uniform ? job.poses : job.normal_data;
#if RADICAL_SKIN_NEON
    skin_packed_neon<OutVertex, Uniform, Tangents>(ps, first, end, job.ortho, job.inv_scale, job.poses, normals, dst);
#else
    skin_packed_scalar<OutVertex, Uniform, Tangents>(ps, first, end, job.ortho, job.inv_scale, job.poses, normals, dst);
#endif
}

struct SkinChunk {
    const PreparedSkin* job;
    uint32_t first, end;
};

std::vector<SkinChunk> chunks;
size_t last_skin_chunks = 0;
int parallel_skin_override = -1;

bool parallel_skin_enabled() {
    if (parallel_skin_override >= 0) return parallel_skin_override != 0;
    static const bool enabled = [] {
        const bool on = env_switch("RADICAL_PARALLEL_SKIN", true);
        if (!on) RLOG("render", "parallel skinning disabled (RADICAL_PARALLEL_SKIN=0)");
        return on;
    }();
    return enabled;
}

template <typename OutVertex>
bool prepare_vertices(const Mesh& mesh, const SkinBonePoses& poses, OutVertex* out_v, PreparedSkin& job,
                      const detail::SkinNormals* prepared = nullptr) {
    const size_t count = poses.poses.size();
    const MeshBlob *positions = mesh.channel(0), *normals = mesh.channel(1), *tangents = mesh.channel(2);
    const MeshBlob *weights = mesh.channel(12), *indices = mesh.channel(13);
    if (!positions || !indices || !count || !mesh.vertex_count() || !mesh.has_cpu_data()) return false;

    const bool has_tangents = (tangents && tangents->size > 0);
    if (!prepared && normals) job.normals.resize(count);
    float inv_scale = prepared ? prepared->inv_scale : 1.0f;
    const OrthoKind ortho = prepared ? prepared->kind :
        normals ? prepare_normal_matrices(poses, job.normals, inv_scale) : OrthoKind::Orthonormal;
    const bool all_uniform_ortho = (ortho != OrthoKind::General);
    const Matrix4* pose_m = poses.poses.data();
    const Matrix4* norm_m = all_uniform_ortho ? pose_m :
        prepared ? prepared->matrices.data() : job.normals.data();
    const uint8_t* valid_b = poses.valid.data();

    const size_t nv = size_t(mesh.vertex_count());
    const int idim = indices->dim;
    const int wdim = weights ? weights->dim : 0;
    const bool fast_pos = (positions->format == gfx::AttribFormat::Float32 && positions->dim == 3);
    const bool fast_nrm = (normals && normals->format == gfx::AttribFormat::Float32 && normals->dim == 3);

    const bool fast_tan = (has_tangents && tangents->format == gfx::AttribFormat::Float32 && tangents->dim == 4);

    // Primary ultra-fast path: pre-packed per-Mesh bone-run streams (zero weight/bounds validation,
    // hoisted per-run bone matrices, 0-rsqrt orthonormal 1-bone normals/tangents, 4-wide NEON normalizer).
    if (fast_pos && fast_nrm && (!has_tangents || (std::is_same_v<OutVertex, SkinnedVertex> && fast_tan))) {
        auto ps = packed_skin_cache().get_or_build(mesh);
        if (ps && count >= ps->max_bone_plus_one && ps->has_tangents == has_tangents) {
            bool valid = true;
            for (size_t i = 0; i < ps->max_bone_plus_one; ++i) {
                if (ps->bone_used[i] && !valid_b[i]) {
                    valid = false;
                    break;
                }
            }
            if (valid) {
                job.ortho = ortho;
                job.inv_scale = inv_scale;
                job.output = reinterpret_cast<uint8_t*>(out_v);
                job.poses = pose_m;
                job.normal_data = norm_m;
#if RADICAL_SKIN_NEON
                // Only non-affine inputs need lane masking for the four-wide normalizer.
                if (!poses.all_affine_row3) {
                    job.affine.resize(ps->max_bone_plus_one);
                    for (size_t i = 0; i < ps->max_bone_plus_one; ++i) {
                        if (!ps->bone_used[i]) continue;
                        Matrix4& m = job.affine[i];
                        m = pose_m[i];
                        m.m[3] = m.m[7] = m.m[11] = 0;
                    }
                    job.poses = job.affine.data();
                }
#endif
                job.packed = std::move(ps);
                job.execute = all_uniform_ortho ? skin_runs<OutVertex, true, false> : skin_runs<OutVertex, false, false>;
                if constexpr (std::is_same_v<OutVertex, SkinnedVertex>) {
                    if (has_tangents)
                        job.execute = all_uniform_ortho ? skin_runs<OutVertex, true, true> : skin_runs<OutVertex, false, true>;
                }
                return true;
            }
        }
    }

    const bool fast_wt = (weights && weights->format == gfx::AttribFormat::Float32 && wdim >= 1 && wdim <= 4);
    const bool fast_idx_u32 =
        (indices->format == gfx::AttribFormat::UInt32 || indices->format == gfx::AttribFormat::SInt32) && idim >= 1 &&
        idim <= 4;
    const bool fast_idx_u16 = (indices->format == gfx::AttribFormat::UInt16 && idim >= 1 && idim <= 4);
    const bool fast_idx_u8 = (indices->format == gfx::AttribFormat::UInt8 && idim >= 1 && idim <= 4);
    const float* pos_f = fast_pos ? reinterpret_cast<const float*>(positions->data()) : nullptr;
    const float* nrm_f = fast_nrm ? reinterpret_cast<const float*>(normals->data()) : nullptr;
    const float* tan_f = fast_tan ? reinterpret_cast<const float*>(tangents->data()) : nullptr;
    const float* wt_f = fast_wt ? reinterpret_cast<const float*>(weights->data()) : nullptr;
    const uint32_t* idx_u32 = fast_idx_u32 ? reinterpret_cast<const uint32_t*>(indices->data()) : nullptr;
    const uint16_t* idx_u16 = fast_idx_u16 ? reinterpret_cast<const uint16_t*>(indices->data()) : nullptr;
    const uint8_t* idx_u8 = fast_idx_u8 ? reinterpret_cast<const uint8_t*>(indices->data()) : nullptr;

    // Specialized fast paths: Float32 pos+normal, optional Float32 tangents, Float32 weights + U32/U16/U8 indices,
    // dim 2 or dim 4 (with 1-bone and 2-bone shortcuts + NEONv1 vectorization on ARMv7).
    if (fast_pos && fast_nrm && fast_wt && (wdim == 2 || wdim == 4) && idim == wdim &&
        (!has_tangents || (std::is_same_v<OutVertex, SkinnedVertex> && fast_tan))) {
        if (!has_tangents) {
            if (fast_idx_u32) {
                dispatch_fast_ortho<OutVertex, false, uint32_t>(all_uniform_ortho, wdim, nv, count, pose_m, norm_m,
                                                                valid_b, pos_f, nrm_f, nullptr, wt_f, idx_u32, out_v);
                return true;
            }
            if (fast_idx_u16) {
                dispatch_fast_ortho<OutVertex, false, uint16_t>(all_uniform_ortho, wdim, nv, count, pose_m, norm_m,
                                                                valid_b, pos_f, nrm_f, nullptr, wt_f, idx_u16, out_v);
                return true;
            }
            if (fast_idx_u8) {
                dispatch_fast_ortho<OutVertex, false, uint8_t>(all_uniform_ortho, wdim, nv, count, pose_m, norm_m,
                                                               valid_b, pos_f, nrm_f, nullptr, wt_f, idx_u8, out_v);
                return true;
            }
        } else if constexpr (std::is_same_v<OutVertex, SkinnedVertex>) {
            if (fast_idx_u32) {
                dispatch_fast_ortho<OutVertex, true, uint32_t>(all_uniform_ortho, wdim, nv, count, pose_m, norm_m,
                                                               valid_b, pos_f, nrm_f, tan_f, wt_f, idx_u32, out_v);
                return true;
            }
            if (fast_idx_u16) {
                dispatch_fast_ortho<OutVertex, true, uint16_t>(all_uniform_ortho, wdim, nv, count, pose_m, norm_m,
                                                               valid_b, pos_f, nrm_f, tan_f, wt_f, idx_u16, out_v);
                return true;
            }
            if (fast_idx_u8) {
                dispatch_fast_ortho<OutVertex, true, uint8_t>(all_uniform_ortho, wdim, nv, count, pose_m, norm_m,
                                                              valid_b, pos_f, nrm_f, tan_f, wt_f, idx_u8, out_v);
                return true;
            }
        }
    }

    const int n_inf = std::min<int>(4, idim);
    for (size_t v = 0; v < nv; ++v) {
        float p[4], n[4]{}, t[4]{}, w[4]{1, 0, 0, 0};
        if (fast_pos) {
            const float* src = pos_f + v * 3;
            p[0] = src[0]; p[1] = src[1]; p[2] = src[2];
        } else {
            positions->read_floats(v, p);
        }
        if (fast_nrm) {
            const float* src = nrm_f + v * 3;
            n[0] = src[0]; n[1] = src[1]; n[2] = src[2];
        } else if (normals) {
            normals->read_floats(v, n);
        }
        if constexpr (std::is_same_v<OutVertex, SkinnedVertex>) {
            if (fast_tan) {
                const float* src = tan_f + v * 4;
                t[0] = src[0]; t[1] = src[1]; t[2] = src[2]; t[3] = src[3];
            } else if (has_tangents) {
                tangents->read_floats(v, t);
            }
        }
        if (fast_wt) {
            const float* src = wt_f + v * size_t(wdim);
            w[0] = w[1] = w[2] = w[3] = 0.0f;
            for (int j = 0; j < wdim; ++j) w[j] = src[j];
        } else if (weights) {
            weights->read_floats(v, w);
        }

        uint32_t bi[4]{};
        bool bi_ok[4]{};
        if (fast_idx_u32) {
            const uint32_t* src = idx_u32 + v * size_t(idim);
            for (int j = 0; j < n_inf; ++j) {
                bi[j] = src[j];
                bi_ok[j] = (src[j] < count);
            }
        } else if (fast_idx_u16) {
            const uint16_t* src = idx_u16 + v * size_t(idim);
            for (int j = 0; j < n_inf; ++j) {
                bi[j] = src[j];
                bi_ok[j] = (src[j] < count);
            }
        } else if (fast_idx_u8) {
            const uint8_t* src = idx_u8 + v * size_t(idim);
            for (int j = 0; j < n_inf; ++j) {
                bi[j] = src[j];
                bi_ok[j] = (src[j] < count);
            }
        } else {
            float ids[4]{};
            indices->read_floats(v, ids);
            for (int j = 0; j < n_inf; ++j) {
                if (ids[j] >= 0.0f && ids[j] < float(count)) {
                    bi[j] = uint32_t(ids[j]);
                    bi_ok[j] = true;
                }
            }
        }

        const Vector3 vp{p[0], p[1], p[2]};
        const Vector3 vn{n[0], n[1], n[2]};
        const Vector3 vt{t[0], t[1], t[2]};
        Vector3 pos{}, normal{}, tangent{};
        float sum = 0;
        for (int j = 0; j < n_inf; ++j) {
            const float wj = w[j];
            if (!(wj > 0.0f) || !bi_ok[j] || !std::isfinite(wj)) continue;
            const uint32_t ij = bi[j];
            if (!valid_b[ij]) continue;
            accumulate(pos, pose_m[ij].point(vp), wj);
            if (normals) accumulate(normal, norm_m[ij].vector(vn), wj);
            if constexpr (std::is_same_v<OutVertex, SkinnedVertex>) {
                if (has_tangents) accumulate(tangent, pose_m[ij].vector(vt), wj);
            }
            sum += wj;
        }
        // Missing/destroyed joints leave their slots intact. Renormalize surviving influences
        // and keep the original vertex when none remain.
        if (sum == 0.0f) {
            write_skinned_vertex(out_v[v], vp, vn, {t[0], t[1], t[2], t[3]});
            continue;
        }
        const float inv_sum = 1.0f / sum;
        if constexpr (std::is_same_v<OutVertex, SkinnedVertex>) {
            if (has_tangents) tangent = unit(tangent);
        }
        write_skinned_vertex(out_v[v], {pos.x * inv_sum, pos.y * inv_sum, pos.z * inv_sum},
                             normals ? unit(normal) : normal, {tangent.x, tangent.y, tangent.z, t[3]});
    }
    return true;
}

}  // namespace

void BoneBounds::include(Vector3 p) {
    lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
    hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
}

void BoneBounds::bounds(Vector3& center, Vector3& extents) const {
    center = unity_math::scale(unity_math::add(lo, hi), 0.5f);
    extents = unity_math::scale(unity_math::sub(hi, lo), 0.5f);
}

static uint64_t g_bone_bounds_epoch = 1;

uint64_t detail::bone_bounds_epoch() noexcept { return g_bone_bounds_epoch; }

void Mesh::set_bone_bounds(const std::vector<BoneBounds>& bounds) {
    if (bounds.size() != bind_poses().size()) return;
    extra().bone_bounds = bounds;
    extra().bone_bounds_revision = revision();
    ++g_bone_bounds_epoch;
}

const std::vector<BoneBounds>& Mesh::bone_bounds() const {
    static const std::vector<BoneBounds> empty;
    const auto& binds = bind_poses();
    if (binds.empty()) return empty;
    auto& boxes = extra_->bone_bounds;
    if (extra_->bone_bounds_revision == revision()) return boxes;

    // Meshes without m_BonesAABB and meshes edited at runtime need the same boxes. A blended
    // vertex contributes its full bind position to every influencing bone, not its weighted pose.
    const MeshBlob *positions = channel(0), *weights = channel(12), *indices = channel(13);
    if (!positions || !indices || !has_cpu_data()) return empty;
    boxes.assign(binds.size(), {});
    for (int v = 0; v < vertex_count(); ++v) {
        float p[4], ids[4], w[4]{1};
        positions->read_floats(v, p);
        indices->read_floats(v, ids);
        if (weights) weights->read_floats(v, w);
        for (int j = 0; j < 4 && j < indices->dim; ++j) {
            if (!(w[j] > 0 && std::isfinite(w[j]) && ids[j] >= 0 && ids[j] < float(binds.size()))) continue;
            const size_t i = size_t(ids[j]);
            boxes[i].include(binds[i].point({p[0], p[1], p[2]}));
        }
    }
    extra_->bone_bounds_revision = revision();
    return boxes;
}

namespace {

uint64_t g_pose_bounds_recomputes = 0;

struct CachedPoseBounds {
    bool valid = false;
    bool has_bounds = false;
    bool has_tcache_stamp = false;
    const Mesh* mesh = nullptr;
    uint32_t mesh_creation = 0;
    uint64_t mesh_rev = 0;
    uint64_t bone_bounds_epoch = 0;
    uint64_t graveyard_epoch = 0;
    uint64_t tf_class_gen = 0;
    uint64_t rt_class_gen = 0;
    size_t bone_count = 0;
    uint64_t bone_hash = 0;
    const Transform* root = nullptr;
    uint32_t root_creation = 0;
    uint64_t tgen = 0;
    uint64_t ui_tgen = 0;
    const detail::TransformWorldCache* tcache_ptr = nullptr;
    uint32_t tcache_epoch = 0;
    uint32_t root_world_ver = 0;
    std::vector<uint32_t> active_bones;      // non-empty bone_bounds() indices
    std::vector<uint32_t> active_bone_vers;  // parallel to active_bones (0 = null/destroyed bone)
    Vector3 center{};
    Vector3 extents{};
};

// One topological order for all parts of the rig, including intermediate non-bone
// transforms. Node zero is the renderer's identity in its own space.
struct LocalRig {
    struct Node {
        const Transform* transform;
        uint32_t parent;
        uint64_t evaluated = 0;
        uint64_t last_ver = UINT64_MAX;
        uint64_t parent_rev = 0;
        uint64_t local_rev = 0;
    };
    const Transform* root = nullptr;
    uint64_t reparent = 0;
    // Refreshing existing nodes cannot tell whether an external bone has joined
    // the hierarchy. Keep its original generation for parts that need a new plan.
    uint64_t missing_slots_generation = 0;
    std::vector<Node> nodes;
    std::vector<uint32_t> slots;
    std::vector<Matrix4> local;
    uint64_t batch = 0, transform_gen = 0;
    size_t group = 0;

    bool slots_current(uint64_t generation) const {
        return !missing_slots_generation || missing_slots_generation == generation;
    }

    bool node_valid(const Node& node) const {
        const auto* t = node.transform;
        return t && !t->is_destroyed() && t->class_id == ClassID::Transform &&
               t->parent == nodes[node.parent].transform;
    }

    bool refresh(uint64_t generation) {
        // local_root already validated node zero and its ancestors.
        for (size_t n = 1; n < nodes.size(); ++n)
            if (!node_valid(nodes[n])) return false;
        reparent = generation;
        return true;
    }
};

struct LocalPlan {
    std::shared_ptr<LocalRig> rig;
    uint64_t id = 0;
    const Mesh* mesh = nullptr;
    uint64_t revision = 0;
    uint32_t creation = 0;
    std::vector<uint32_t> order, outputs;
    std::vector<uint64_t> output_revs;
    std::vector<Matrix4> output_poses;
    std::vector<uint8_t> output_affine;
};

struct CachedBonePtrs {
    uint64_t graveyard_epoch = 0;
    size_t bone_count = 0;
    uint64_t bone_hash = 0;
    std::vector<Transform*> ptrs;
    LocalPlan plan;
    CachedPoseBounds world_bounds;
    CachedPoseBounds local_bounds;
};

struct BoneResolveCache {
    static constexpr size_t kRecentCap = 8;
    std::unordered_map<const SkinnedMeshRenderer*, CachedBonePtrs> entries;
    const SkinnedMeshRenderer* recent_keys[kRecentCap]{};
    CachedBonePtrs* recent_vals[kRecentCap]{};
    size_t recent_next = 0;

    void erase(const SkinnedMeshRenderer* skin) {
        for (size_t i = 0; i < kRecentCap; ++i) {
            if (recent_keys[i] == skin) {
                recent_keys[i] = nullptr;
                recent_vals[i] = nullptr;
            }
        }
        entries.erase(skin);
    }

    CachedBonePtrs& lookup(const SkinnedMeshRenderer* skin) {
        for (size_t i = 0; i < kRecentCap; ++i) {
            if (recent_keys[i] == skin && recent_vals[i]) return *recent_vals[i];
        }
        auto& e = entries[skin];
        recent_keys[recent_next] = skin;
        recent_vals[recent_next] = &e;
        recent_next = (recent_next + 1) & (kRecentCap - 1);
        return e;
    }
};

BoneResolveCache& bone_resolve_cache() {
    static BoneResolveCache* c = new BoneResolveCache();  // outlives static teardown
    return *c;
}

inline void ensure_bone_ptrs(CachedBonePtrs& cached, const SkinnedMeshRenderer& skin, size_t need_count,
                             uint64_t bhash, uint64_t g_epoch) {
    if (cached.graveyard_epoch == g_epoch && cached.bone_count == skin.bone_ids.size() &&
        cached.bone_hash == bhash && cached.ptrs.size() >= need_count) {
        return;
    }
    cached.plan = {};
    cached.graveyard_epoch = g_epoch;
    cached.bone_count = skin.bone_ids.size();
    cached.bone_hash = bhash;
    cached.ptrs.resize(skin.bone_ids.size(), nullptr);
    for (size_t i = 0; i < skin.bone_ids.size(); ++i) {
        Transform* bone = fast_object_cast<Transform>(find_object(skin.bone_ids[i]));
        if (bone) {
            bone->mark_cull_bound();
            bone->watch_skin_bone();
        }
        cached.ptrs[i] = bone;
    }
}

inline Transform* resolve_bone_at(CachedBonePtrs& cached, const SkinnedMeshRenderer& skin, size_t i) {
    const int32_t want_id = skin.bone_ids[i];
    if (want_id == 0) return nullptr;
    Transform* t = cached.ptrs[i];
    if (!t || t->is_destroyed() || t->instance_id != want_id) {
        t = fast_object_cast<Transform>(find_object(want_id));
        if (t) {
            t->mark_cull_bound();
            t->watch_skin_bone();
        }
        if (cached.ptrs[i] != t) cached.plan = {};
        cached.ptrs[i] = t;
    }
    return (t && !t->is_destroyed()) ? t : nullptr;
}

// Union in the requested space. Rotating an already merged local box would inflate it.
bool pose_bounds(const SkinnedMeshRenderer& skin, bool local, Vector3& center, Vector3& extents,
                 detail::TransformWorldCache* tcache = nullptr) {
    const Mesh* mesh = skin.active_mesh();
    if (!mesh || skin.bone_ids.empty()) return false;

    const uint32_t mesh_creation = mesh->creation;
    const uint64_t mesh_rev = mesh->revision();
    const uint64_t g_epoch = cull_retire_epoch();
    const uint64_t tf_class_gen = class_generation(ClassID::Transform);
    const uint64_t rt_class_gen = class_generation(ClassID::RectTransform);
    const uint64_t bhash = skin.bone_ids_hash();
    const uint64_t tgen = bone_transform_generation();
    const uint64_t ui_tgen = ui_transform_change_generation();
    const Transform* root = local ? skin.render_transform() : nullptr;
    const uint32_t root_creation = root ? root->creation : 0u;
    if (root) root->watch_skin_bone();

    CachedBonePtrs& cached = bone_resolve_cache().lookup(&skin);
    CachedPoseBounds& pb = local ? cached.local_bounds : cached.world_bounds;
    const bool meta_match =
        pb.valid && pb.mesh == mesh && pb.mesh_creation == mesh_creation && pb.mesh_rev == mesh_rev &&
        pb.bone_bounds_epoch == g_bone_bounds_epoch && pb.bone_count == skin.bone_ids.size() &&
        pb.bone_hash == bhash && pb.root == root && pb.root_creation == root_creation;

    const bool tcache_stamp_valid =
        !tcache || !pb.has_tcache_stamp ||
        (pb.tcache_ptr == tcache && pb.tcache_epoch == tcache->tcache_epoch);
    if (meta_match && tcache_stamp_valid && pb.graveyard_epoch == g_epoch && pb.tf_class_gen == tf_class_gen &&
        pb.rt_class_gen == rt_class_gen && pb.tgen == tgen && pb.ui_tgen == ui_tgen) {
        if (!pb.has_bounds) return false;
        center = pb.center;
        extents = pb.extents;
        return true;
    }

    const auto& boxes = mesh->bone_bounds();
    const size_t count = std::min(boxes.size(), skin.bone_ids.size());
    ensure_bone_ptrs(cached, skin, count, bhash, g_epoch);

    // Cross-frame per-bone world_ver check: when a TransformWorldCache is supplied, stationary rigs
    // reuse their cached bounds without matrix/AABB work even while unrelated transforms move.
    if (tcache && meta_match && pb.has_tcache_stamp && pb.tcache_ptr == tcache &&
        pb.tcache_epoch == tcache->tcache_epoch && pb.active_bones.size() == pb.active_bone_vers.size()) {
        bool unchanged = true;
        if (local) {
            if (root) {
                uint32_t rslot = tcache->inline_valid_slot(root);
                if (rslot == detail::TransformWorldCache::kInvalid) rslot = tcache->resolve_idx(root);
                const uint32_t rwv = tcache->world_ver_at(rslot);
                if (rwv == 0u || rwv != pb.root_world_ver) unchanged = false;
            } else if (pb.root_world_ver != 0u) {
                unchanged = false;
            }
        }
        if (unchanged) {
            const uint32_t* active_idx = pb.active_bones.data();
            const uint32_t* prev_vers = pb.active_bone_vers.data();
            const size_t n_active = pb.active_bones.size();
            for (size_t k = 0; k < n_active; ++k) {
                const uint32_t bi = active_idx[k];
                Transform* bone = resolve_bone_at(cached, skin, bi);
                if (!bone) {
                    if (prev_vers[k] != 0u) {
                        unchanged = false;
                        break;
                    }
                    continue;
                }
                uint32_t bslot = tcache->inline_valid_slot(bone);
                if (bslot == detail::TransformWorldCache::kInvalid) bslot = tcache->resolve_idx(bone);
                const uint32_t wver = tcache->world_ver_at(bslot);
                if (wver == 0u || wver != prev_vers[k]) {
                    unchanged = false;
                    break;
                }
            }
        }
        if (unchanged) {
            pb.graveyard_epoch = g_epoch;
            pb.tf_class_gen = tf_class_gen;
            pb.rt_class_gen = rt_class_gen;
            pb.tgen = tgen;
            pb.ui_tgen = ui_tgen;
            if (!pb.has_bounds) return false;
            center = pb.center;
            extents = pb.extents;
            return true;
        }
    }

    ++g_pose_bounds_recomputes;
    Matrix4 inverse = Matrix4::identity();
    uint32_t root_wv = 0u;
    if (local && root) {
        if (tcache) {
            const uint32_t rslot = tcache->resolve_idx(root);
            inverse = tcache->world_inv_at(rslot);
            root_wv = tcache->world_ver_at(rslot);
        } else {
            inverse = transform_world_to_local(root);
        }
    }
    pb.active_bones.clear();
    pb.active_bone_vers.clear();
    if (tcache) {
        pb.active_bones.reserve(count);
        pb.active_bone_vers.reserve(count);
    }

    BoneBounds result;
    bool any_bone = false;
    for (size_t i = 0; i < count; ++i) {
        if (boxes[i].empty()) continue;
        Transform* bone = resolve_bone_at(cached, skin, i);
        // Unity uses identity for a null slot but falls back to authored bounds without a rig.
        any_bone |= bone != nullptr;
        Matrix4 world_storage;
        const Matrix4* world_ptr = nullptr;
        uint32_t bone_wv = 0u;
        if (bone) {
            if (tcache) {
                const uint32_t bslot = tcache->resolve_idx(bone);
                world_ptr = &tcache->world_at(bslot);
                bone_wv = tcache->world_ver_at(bslot);
            } else {
                world_storage = transform_local_to_world(bone);
                world_ptr = &world_storage;
            }
        } else {
            world_storage = Matrix4::identity();
            world_ptr = &world_storage;
        }
        if (tcache) {
            pb.active_bones.push_back(uint32_t(i));
            pb.active_bone_vers.push_back(bone_wv);
        }
        Vector3 c, e, tc, te;
        boxes[i].bounds(c, e);
        detail::transform_aabb(local ? inverse.mul_affine(*world_ptr) : *world_ptr, c, e, tc, te);
        result.include(unity_math::sub(tc, te));
        result.include(unity_math::add(tc, te));
    }

    pb.valid = true;
    pb.mesh = mesh;
    pb.mesh_creation = mesh_creation;
    pb.mesh_rev = mesh_rev;
    pb.bone_bounds_epoch = g_bone_bounds_epoch;
    pb.graveyard_epoch = g_epoch;
    pb.tf_class_gen = tf_class_gen;
    pb.rt_class_gen = rt_class_gen;
    pb.bone_count = skin.bone_ids.size();
    pb.bone_hash = bhash;
    pb.root = root;
    pb.root_creation = root_creation;
    pb.tgen = tgen;
    pb.ui_tgen = ui_tgen;
    if (tcache) {
        pb.has_tcache_stamp = true;
        pb.tcache_ptr = tcache;
        pb.tcache_epoch = tcache->tcache_epoch;
        pb.root_world_ver = root_wv;
    } else {
        pb.has_tcache_stamp = false;
        pb.tcache_ptr = nullptr;
        pb.tcache_epoch = 0;
        pb.root_world_ver = 0;
    }
    if (!any_bone || result.empty()) {
        pb.has_bounds = false;
        return false;
    }
    result.bounds(center, extents);
    pb.has_bounds = true;
    pb.center = center;
    pb.extents = extents;
    return true;
}

uint64_t root_version(const Transform* t) {
    uint64_t version = 0;
    for (; t; t = t->parent) version = std::max(version, t->transform_version);
    return version;
}

}  // namespace

uint64_t pose_bounds_recomputes_for_test() { return g_pose_bounds_recomputes; }
void reset_pose_bounds_recomputes_for_test() { g_pose_bounds_recomputes = 0; }

void SkinnedMeshRenderer::compute_local_bounds(Vector3& center, Vector3& extents) const {
    if (update_when_offscreen && pose_bounds(*this, true, center, extents)) return;
    Renderer::compute_local_bounds(center, extents);
}

void SkinnedMeshRenderer::compute_world_bounds(Vector3& center, Vector3& extents,
                                               detail::TransformWorldCache* tcache) const {
    // Unity restores localBounds immediately on switching off, but a world box already
    // evaluated this frame remains observable until the next frame or a root transform change.
    if (!update_when_offscreen && dynamic_world_frame_ == frame_number() &&
        dynamic_root_version_ == root_version(render_transform())) {
        center = dynamic_center_;
        extents = dynamic_extents_;
        return;
    }
    if (update_when_offscreen && pose_bounds(*this, false, center, extents, tcache)) {
        dynamic_world_frame_ = frame_number();
        dynamic_root_version_ = root_version(render_transform());
        dynamic_center_ = center;
        dynamic_extents_ = extents;
        return;
    }
    Renderer::compute_world_bounds(center, extents);
}

void SkinnedMeshRenderer::compute_world_bounds(Vector3& center, Vector3& extents) const {
    compute_world_bounds(center, extents, nullptr);
}

bool SkinnedMeshRenderer::has_active_dynamic_world_bounds() const noexcept {
    return dynamic_world_frame_ == frame_number();
}

int32_t Mesh::rigid_single_bone_index() const {
    if (vertex_count_ <= 0) return -1;
    ensure_loaded();
    if (!extra_ || extra_->bind_poses.empty() || vertex_count_ <= 0) return -1;
    if (extra_->rigid_single_bone_rev == revision_) return extra_->rigid_single_bone_idx;
    extra_->rigid_single_bone_rev = revision_;
    extra_->rigid_single_bone_idx = -1;
    const MeshBlob* indices = channel(13);
    const MeshBlob* weights = channel(12);
    if (!has_channel(0) || !indices || !has_cpu_data()) return -1;
    const size_t nv = size_t(vertex_count_);
    const size_t bind_count = extra_->bind_poses.size();
    const int idim = indices->dim;
    const int wdim = weights ? weights->dim : 0;
    if (idim <= 0) return -1;
    const bool fast_idx_u32 =
        (indices->format == gfx::AttribFormat::UInt32 || indices->format == gfx::AttribFormat::SInt32) && idim <= 4;
    const bool fast_idx_u16 = (indices->format == gfx::AttribFormat::UInt16) && idim <= 4;
    const bool fast_idx_u8 = (indices->format == gfx::AttribFormat::UInt8) && idim <= 4;
    const bool fast_wt = (weights && weights->format == gfx::AttribFormat::Float32 && wdim >= 1 && wdim <= 4);
    const float* wt_f = fast_wt ? reinterpret_cast<const float*>(weights->data()) : nullptr;
    const int n_inf = std::min(4, idim);

    int32_t target = -1;
    if (fast_idx_u32) {
        target = find_rigid_single_bone_typed(reinterpret_cast<const uint32_t*>(indices->data()), nv, idim, n_inf,
                                              bind_count, weights, wt_f, wdim);
    } else if (fast_idx_u16) {
        target = find_rigid_single_bone_typed(reinterpret_cast<const uint16_t*>(indices->data()), nv, idim, n_inf,
                                              bind_count, weights, wt_f, wdim);
    } else if (fast_idx_u8) {
        target = find_rigid_single_bone_typed(reinterpret_cast<const uint8_t*>(indices->data()), nv, idim, n_inf,
                                              bind_count, weights, wt_f, wdim);
    } else {
        for (size_t v = 0; v < nv; ++v) {
            float ids[4]{}, w[4]{1, 0, 0, 0};
            indices->read_floats(v, ids);
            if (weights) weights->read_floats(v, w);
            bool bound = false;
            for (int j = 0; j < n_inf; ++j) {
                const float wj = w[j];
                if (!valid_weight(wj)) continue;
                if (!(ids[j] >= 0.0f && ids[j] < float(bind_count))) continue;
                const int32_t bj = int32_t(uint32_t(ids[j]));
                if (target < 0) {
                    target = bj;
                } else if (bj != target) {
                    return -1;
                }
                bound = true;
            }
            if (!bound) return -1;
        }
    }
    extra_->rigid_single_bone_idx = target;
    return target;
}

bool Mesh::is_rigid_single_bone() const { return rigid_single_bone_index() >= 0; }

bool try_rigid_single_bone_world(const Mesh& mesh, const SkinnedMeshRenderer& skin, const Matrix4& world,
                                 Matrix4& out_world, detail::TransformWorldCache* tcache) {
    if (skin.bone_ids.empty()) return false;
    const int32_t bone_idx = mesh.rigid_single_bone_index();
    if (bone_idx < 0) return false;
    if (size_t(bone_idx) >= skin.bone_ids.size()) {
        out_world = world;
        return true;
    }
    const uint64_t g_epoch = cull_retire_epoch();
    const uint64_t bhash = skin.bone_ids_hash();
    CachedBonePtrs& cached = bone_resolve_cache().lookup(&skin);
    ensure_bone_ptrs(cached, skin, size_t(bone_idx) + 1, bhash, g_epoch);
    Transform* bone = resolve_bone_at(cached, skin, size_t(bone_idx));
    if (!bone) {
        out_world = world;
        return true;
    }
    const Matrix4& bw = tcache ? tcache->world_at(tcache->resolve_idx(bone)) : transform_local_to_world(bone);
    out_world = bw.mul_affine(mesh.bind_poses()[size_t(bone_idx)]);
    return true;
}

namespace {

float g_skin_pose_eps_override = -1.0f;

// Fast 3D affine inverse with exact bottom row [0, 0, 0, 1] (avoids Matrix4::inverse()'s ~1 ULP
// drift in m[15] that otherwise breaks mul_affine() and prepare_normal_matrices() affine checks).
Matrix4 invert_affine_or_general(const Matrix4& a) {
    const float* m = a.m;
    if (m[3] == 0.0f && m[7] == 0.0f && m[11] == 0.0f && m[15] == 1.0f) {
        const float c00 = m[5] * m[10] - m[9] * m[6];
        const float c10 = -(m[4] * m[10] - m[8] * m[6]);
        const float c20 = m[4] * m[9] - m[8] * m[5];
        const float det = m[0] * c00 + m[1] * c10 + m[2] * c20;
        if (det != 0.0f && std::isfinite(det)) {
            const float inv = 1.0f / det;
            if (std::isfinite(inv)) {
                Matrix4 o{};
                o.m[0] = c00 * inv;
                o.m[4] = c10 * inv;
                o.m[8] = c20 * inv;
                o.m[1] = -(m[1] * m[10] - m[9] * m[2]) * inv;
                o.m[5] = (m[0] * m[10] - m[8] * m[2]) * inv;
                o.m[9] = -(m[0] * m[9] - m[8] * m[1]) * inv;
                o.m[2] = (m[1] * m[6] - m[5] * m[2]) * inv;
                o.m[6] = -(m[0] * m[6] - m[4] * m[2]) * inv;
                o.m[10] = (m[0] * m[5] - m[4] * m[1]) * inv;
                const float tx = m[12], ty = m[13], tz = m[14];
                o.m[12] = -(o.m[0] * tx + o.m[4] * ty + o.m[8] * tz);
                o.m[13] = -(o.m[1] * tx + o.m[5] * ty + o.m[9] * tz);
                o.m[14] = -(o.m[2] * tx + o.m[6] * ty + o.m[10] * tz);
                o.m[15] = 1.0f;
                return o;
            }
        }
    }
    return a.inverse();
}

bool affine_row3(const Matrix4& m) {
    return m.m[3] == 0 && m.m[7] == 0 && m.m[11] == 0 && m.m[15] == 1;
}

// Detached renderers and arbitrary draw matrices (including scaled bakes) retain
// the world-space contract. Only a validated cull slot can authorize cancellation.
const Transform* local_root(const SkinnedMeshRenderer& skin, const detail::TransformWorldCache* cache,
                            uint32_t version, const Matrix4* world) {
    if (!cache || !version || !skin.game_object || cache->invalidated_in_pass) return nullptr;
    const Transform* root = skin.render_transform();
    if (!root || root->is_destroyed() || root->class_id != ClassID::Transform) return nullptr;
    const uint32_t slot = cache->lookup_slot(root);
    if (slot == cache->kInvalid) return nullptr;
    const auto& entry = cache->hot[slot];
    if (entry.world_ver != version || entry.checked_stamp != cache->pass_stamp ||
        (world && std::memcmp(world, &cache->world_at(slot), sizeof(Matrix4)))) return nullptr;
    // A zero-scale ancestor followed by rotations can give a nonzero rounded
    // determinant at the root. Check the cached chain, without resolving bones.
    for (uint32_t i = slot; i != cache->kInvalid; i = cache->hot[i].parent_slot) {
        const auto& e = cache->hot[i];
        if (!cache->invertible_at(i) || !e.key || e.key->class_id != ClassID::Transform) return nullptr;
    }
    return root;
}

std::shared_ptr<LocalRig> build_rig(const CachedBonePtrs& cached, const Transform* root, uint64_t reparent) {
    // Only the cold path searches for siblings. Shared parts always run on the
    // same worker and use one contiguous array of root-relative matrices.
    for (const auto& entry : bone_resolve_cache().entries) {
        const auto& other = entry.second;
        const auto& rig = other.plan.rig;
        if (&other != &cached && rig && rig->root == root && rig->reparent == reparent && rig->slots_current(reparent) &&
            other.graveyard_epoch == cached.graveyard_epoch && other.bone_hash == cached.bone_hash &&
            other.ptrs == cached.ptrs) return rig;
    }
    auto rig = std::make_shared<LocalRig>();
    if (root) const_cast<Transform*>(root)->mark_cull_bound();
    rig->root = root;
    rig->reparent = reparent;
    rig->nodes.push_back({root, 0, 0, UINT64_MAX, 0, 1});
    std::unordered_map<const Transform*, uint32_t> indices{{root, 0}};
    std::vector<const Transform*> chain;
    for (const Transform* bone : cached.ptrs) {
        chain.clear();
        uint32_t parent = UINT32_MAX;
        for (auto* t = bone; t && !t->is_destroyed() && t->class_id == ClassID::Transform; t = t->parent) {
            auto it = indices.find(t);
            if (it != indices.end()) {
                parent = it->second;
                break;
            }
            chain.push_back(t);
        }
        // External, missing and layout-driven paths have no local slot.
        if (parent != UINT32_MAX) {
            for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
                const_cast<Transform*>(*it)->mark_cull_bound();
                rig->nodes.push_back({*it, parent});
                parent = uint32_t(rig->nodes.size() - 1);
                indices.emplace(*it, parent);
            }
        } else {
            rig->missing_slots_generation = reparent;
        }
        rig->slots.push_back(parent);
    }
    rig->local.resize(rig->nodes.size());
    rig->local[0] = Matrix4::identity();
    return rig;
}

bool local_nodes_valid(const LocalPlan& plan, const SkinBoneWorldStamp* stamp = nullptr) {
    const auto& nodes = plan.rig->nodes;
    for (size_t i = 0; i < plan.order.size(); ++i) {
        const auto& node = nodes[plan.order[i]];
        if (!plan.rig->node_valid(node) ||
            (stamp && stamp->local_versions[i] != node.transform->transform_version)) return false;
    }
    return true;
}

LocalPlan* local_plan(CachedBonePtrs& cached, const Transform* root, const Mesh& mesh, size_t count) {
    auto& plan = cached.plan;
    const uint64_t reparent = transform_reparent_generation();
    bool same_mesh = plan.mesh == &mesh && plan.revision == mesh.revision() && plan.creation == mesh.creation;
    if (!plan.rig || plan.rig->root != root ||
        ((!plan.id || !same_mesh) && !plan.rig->slots_current(reparent)) ||
        (plan.rig->reparent != reparent && (!plan.id || !plan.rig->refresh(reparent)))) {
        plan.rig = build_rig(cached, root, reparent);
        same_mesh = false;
    }
    if (!same_mesh) {
        plan.mesh = &mesh;
        plan.revision = mesh.revision();
        plan.creation = mesh.creation;
        plan.order.clear();
        plan.outputs.clear();
        plan.id = 0;
        const auto& rig = *plan.rig;
        const auto packed = packed_skin_cache().get_or_build(mesh);
        std::vector<uint8_t> needed(rig.nodes.size());
        for (uint32_t i = 0; i < count; ++i) {
            if (packed && !packed->uses_bone(i)) continue;
            uint32_t n = rig.slots[i];
            if (n == UINT32_MAX) return nullptr;
            plan.outputs.push_back(i);
            while (n && !needed[n]) {
                needed[n] = 1;
                n = rig.nodes[n].parent;
            }
        }
        for (uint32_t n = 1; n < needed.size(); ++n)
            if (needed[n]) plan.order.push_back(n);
        plan.output_revs.assign(plan.outputs.size(), 0);
        plan.output_poses.resize(plan.outputs.size());
        plan.output_affine.assign(plan.outputs.size(), 0);
        static uint64_t next_plan = 0;
        plan.id = ++next_plan;
    }
    if (!plan.id || !local_nodes_valid(plan)) return nullptr;
    return &plan;
}

struct SkinGroups;

struct PoseWork {
    LocalPlan* plan;
    const Matrix4* binds;
    SkinBonePoses* poses;
    SkinBoneWorldStamp* stamp;
    detail::SkinPoseJob* job;
    PoseWork* next;
    std::shared_ptr<const PackedSkin> packed;
    std::shared_ptr<const SkinGroups> groups;
    float epsilon;
    bool normals;
};

void evaluate_local(const PoseWork& work) {
    LocalPlan& plan = *work.plan;
    auto& rig = *plan.rig;
    for (size_t i = 0; i < plan.order.size(); ++i) {
        const uint32_t n = plan.order[i];
        auto& node = rig.nodes[n];
        const uint64_t ver = node.transform->transform_version;
        if (work.stamp) work.stamp->local_versions[i] = ver;
        if (node.evaluated == rig.transform_gen) continue;
        const uint64_t p_rev = rig.nodes[node.parent].local_rev;
        if (node.local_rev != 0 && node.last_ver == ver && node.parent_rev == p_rev) {
            node.evaluated = rig.transform_gen;
            continue;
        }
        const Matrix4 local = transform_local_matrix(node.transform);
        rig.local[n] = node.parent ? rig.local[node.parent].mul_affine(local) : local;
        node.last_ver = ver;
        node.parent_rev = p_rev;
        ++node.local_rev;
        node.evaluated = rig.transform_gen;
    }
    auto& out = *work.poses;
    const size_t nout = plan.outputs.size();
    for (size_t oi = 0; oi < nout; ++oi) {
        const uint32_t i = plan.outputs[oi];
        const uint32_t slot = rig.slots[i];
        const uint64_t rev = rig.nodes[slot].local_rev;
        if (plan.output_revs[oi] != rev) {
            const Matrix4 pose = rig.local[slot].mul_affine(work.binds[i]);
            plan.output_poses[oi] = pose;
            plan.output_affine[oi] = affine_row3(pose) ? 1u : 0u;
            plan.output_revs[oi] = rev;
        }
        out.poses[i] = plan.output_poses[oi];
        out.all_affine_row3 &= (plan.output_affine[oi] != 0u);
        out.valid[i] = 1;
    }
}

// World-space fallback only. The common local path never touches this table.
// Allocation-free per-frame shared-skeleton cache for compute_skin_bone_poses():
// 1) Root-inverse cache (32-entry direct-mapped table keyed on exact 64-byte `world` matrix):
//    pure mathematical memoization of `invert_affine_or_general(world)` so multi-part rigs sharing
//    a root Transform invert `world` once across all body parts (and shadow/depth/color passes).
// 2) Shared `(root, bone) -> local * bone_world` cache (1024-entry direct-mapped table, invalidated
//    in O(1) via a monotonic generation stamp whenever TransformWorldCache epoch/pass_stamp or any
//    transform/graveyard epoch advances): eliminates redundant `tcache->resolve_idx()` lookups and
//    `local.mul_affine(bw)` 4x4 multiplies across SkinnedMeshRenderers sharing a skeleton.
struct SkinPoseFrameCache {
    static constexpr size_t kRootSlots = 32;
    static constexpr size_t kBoneSlots = 1024;

    struct RootEntry {
        uint64_t hash = 0;
        Matrix4 world{};
        Matrix4 inv{};
        bool valid = false;
    };
    struct BoneEntry {
        uint32_t gen = 0;
        uint32_t root_world_ver = 0;
        uint32_t bone_creation = 0;
        uint32_t bone_world_ver = 0;
        const Transform* bone = nullptr;
        uint64_t root_hash = 0;
        Matrix4 local_bw{};
    };

    RootEntry roots[kRootSlots];
    BoneEntry bones[kBoneSlots];

    const detail::TransformWorldCache* epoch_tcache = nullptr;
    uint32_t epoch_tcache_epoch = 0;
    uint32_t epoch_pass_stamp = 0;
    uint64_t epoch_tgen = 0;
    uint64_t epoch_ui_tgen = 0;
    uint64_t epoch_graveyard = 0;
    uint32_t bone_gen = 1;

    uint64_t root_inv_hits = 0;
    uint64_t bone_local_hits = 0;

    static uint64_t hash_matrix(const Matrix4& m) noexcept {
        uint64_t h = 14695981039346656037ull;
        uint64_t words[8];
        std::memcpy(words, m.m, sizeof(words));
        for (uint64_t w : words) {
            h ^= w;
            h *= 1099511628211ull;
        }
        return h ? h : 1ull;
    }

    const Matrix4& get_root_inv(const Matrix4& world, uint64_t& out_hash) noexcept {
        const uint64_t h = hash_matrix(world);
        out_hash = h;
        const size_t mask = kRootSlots - 1;
        const size_t idx0 = size_t(h) & mask;
        const size_t idx1 = (idx0 + 1) & mask;
        // 2-way associative probe for collision tolerance with zero heap traffic.
        for (size_t slot : {idx0, idx1}) {
            RootEntry& e = roots[slot];
            if (e.valid && e.hash == h && std::memcmp(e.world.m, world.m, sizeof(world.m)) == 0) {
                ++root_inv_hits;
                return e.inv;
            }
        }
        if (roots[idx0].valid) roots[idx1] = roots[idx0];
        RootEntry& dst = roots[idx0];
        dst.hash = h;
        dst.world = world;
        dst.inv = invert_affine_or_general(world);
        dst.valid = true;
        return dst.inv;
    }

    uint32_t sync_bone_epoch(const detail::TransformWorldCache* tcache, uint64_t g_epoch) noexcept {
        const uint64_t tgen = transform_change_generation();
        const uint64_t ui_tgen = ui_transform_change_generation();
        if (epoch_tcache != tcache || epoch_tcache_epoch != tcache->tcache_epoch ||
            epoch_pass_stamp != tcache->pass_stamp || epoch_tgen != tgen || epoch_ui_tgen != ui_tgen ||
            epoch_graveyard != g_epoch) {
            epoch_tcache = tcache;
            epoch_tcache_epoch = tcache->tcache_epoch;
            epoch_pass_stamp = tcache->pass_stamp;
            epoch_tgen = tgen;
            epoch_ui_tgen = ui_tgen;
            epoch_graveyard = g_epoch;
            if (++bone_gen == 0u) {
                for (BoneEntry& b : bones) b.gen = 0u;
                bone_gen = 1u;
            }
        }
        return bone_gen;
    }

    static size_t bone_slot_index(uint32_t root_world_ver, const Transform* bone) noexcept {
        // Adjacent bones have distinct creation serials, independent of
        // allocator placement. Keep their slots distinct for a shared root.
        const uint32_t h = bone->creation ^ (root_world_ver * 2654435761u);
        return size_t(h) & (kBoneSlots - 1);
    }

    const BoneEntry* find_bone(uint32_t gen, uint32_t root_world_ver, uint64_t root_hash,
                               const Transform* bone) noexcept {
        const size_t idx = bone_slot_index(root_world_ver, bone);
        const BoneEntry& e = bones[idx];
        if (e.gen == gen && e.root_world_ver == root_world_ver && e.root_hash == root_hash && e.bone == bone &&
            e.bone_creation == bone->creation) {
            ++bone_local_hits;
            return &e;
        }
        return nullptr;
    }

    void store_bone(uint32_t gen, uint32_t root_world_ver, uint64_t root_hash, const Transform* bone,
                    uint32_t bone_world_ver, const Matrix4& local_bw) noexcept {
        const size_t idx = bone_slot_index(root_world_ver, bone);
        BoneEntry& e = bones[idx];
        e.gen = gen;
        e.root_world_ver = root_world_ver;
        e.bone_creation = bone->creation;
        e.bone_world_ver = bone_world_ver;
        e.bone = bone;
        e.root_hash = root_hash;
        e.local_bw = local_bw;
    }
};

SkinPoseFrameCache& skin_pose_frame_cache() {
    static SkinPoseFrameCache* c = new SkinPoseFrameCache();  // outlives static teardown
    return *c;
}

}  // namespace

uint64_t skin_root_inv_cache_hits_for_test() { return skin_pose_frame_cache().root_inv_hits; }
uint64_t skin_bone_local_cache_hits_for_test() { return skin_pose_frame_cache().bone_local_hits; }
void reset_skin_frame_cache_stats_for_test() {
    auto& c = skin_pose_frame_cache();
    c.root_inv_hits = 0;
    c.bone_local_hits = 0;
    for (auto& r : c.roots) r.valid = false;
    c.epoch_tcache = nullptr;
}

bool gpu_skin_enabled() {
    static const bool enabled = env_switch("RADICAL_GPU_SKIN", true);
    return enabled;
}

bool supports_gpu_skin(const gfx::Program* vs, size_t bones, bool enabled) {
    if (!enabled || !vs || vs->stage != gfx::Stage::Vertex || !bones || bones > 256) return false;
    const auto* b = vs->uniform_buffer(0);
    if (!b || (b->name != "u_SkinBones" && b->name != "u_SkinBonesScaled") ||
        b->members.size() != 1 || bones > b->bytes / 48) return false;
    const auto& m = b->members.front();
    if (!m.f32 || m.offset || m.components != 4 || bones > m.elements / 3) return false;
    bool ids = false, weights = false;
    for (const auto& in : vs->inputs) {
        if (in.components != 4) continue;
        ids |= in.semantic == gfx::Semantic::BlendIndices;
        weights |= in.semantic == gfx::Semantic::BlendWeight;
    }
    return ids && weights;
}

namespace {

// Inverse-transpose normals differ from the position palette by 1 / scale^2.
// That factor cancels on normalization if it is common to the influences of
// each vertex. Bones in disjoint parts need not share a scale. Build this
// partition only when the cheaper whole-palette check would reject a draw.
struct SkinGroups {
    uint64_t revision = 0;
    static constexpr uint16_t unused = 256;
    std::vector<uint16_t> group;

    uint16_t root(uint16_t i) {
        while (group[i] != i) {
            group[i] = group[group[i]];
            i = group[i];
        }
        return i;
    }

    void build(const Mesh& mesh) {
        revision = mesh.revision();
        group.clear();
        const auto* ids = mesh.channel(13);
        const auto* weights = mesh.channel(12);
        const size_t bones = mesh.bind_poses().size();
        const int count = mesh.vertex_count();
        if (!ids || !weights || !mesh.has_cpu_data() || count <= 0 || !bones || bones > 256 ||
            ids->count() != uint32_t(count) || weights->count() != uint32_t(count) ||
            !ids->dim || ids->dim > 4 || !weights->dim || weights->dim > 4) return;
        group.assign(bones, unused);
        for (int v = 0; v < count; ++v) {
            float indices[4], w[4];
            ids->read_floats(v, indices);
            weights->read_floats(v, w);
            uint16_t first = unused;
            for (int k = 0; k < 4; ++k) {
                if (!w[k]) continue;
                const float id = indices[k];
                if (!(w[k] > 0 && std::isfinite(w[k]) && k < ids->dim &&
                      id >= 0 && id < bones && id == std::floor(id))) {
                    group.clear();
                    return;
                }
                const auto i = uint16_t(id);
                if (group[i] == unused) group[i] = i;
                const auto r = root(i);
                if (first != unused) group[std::max(first, r)] = std::min(first, r);
                first = std::min(first, r);
            }
            if (first == unused) {
                group.clear();
                return;
            }
        }
        for (uint16_t i = 0; i < bones; ++i)
            if (group[i] != unused) group[i] = root(i);
        // A single component covering every slot cannot improve on the first attempt.
        if (std::all_of(group.begin(), group.end(), [](uint16_t g) { return g == 0; })) group.clear();
    }
};

auto& skin_groups() {
    static auto* cache = new std::unordered_map<const Mesh*, std::shared_ptr<const SkinGroups>>();
    return *cache;
}

std::shared_ptr<const SkinGroups> get_skin_groups(const Mesh& mesh) {
    auto [it, inserted] = skin_groups().try_emplace(&mesh);
    if (inserted || !it->second || it->second->revision != mesh.revision()) {
        auto built = std::make_shared<SkinGroups>();
        built->build(mesh);
        it->second = std::move(built);
    }
    return it->second;
}

bool pack_skin_palette_with_packed(const PackedSkin* packed, const SkinBonePoses& poses, std::vector<Vector4>& rows,
                                   bool need_normals, bool* needs_scaled, const uint16_t* groups = nullptr) {
    if (needs_scaled) *needs_scaled = false;
    const size_t n = poses.poses.size();
    if (!n || n > 256 || n != poses.valid.size()) return false;
    struct ScaleRange {
        float min = 0.0f;
        float max = 0.0f;
        bool valid = false;
    };
    ScaleRange scales[256];
    bool have_pose = false;
    const bool known_affine = poses.all_affine_row3;
    rows.resize(3 * n);
    for (size_t i = 0; i < n; ++i) {
        if (groups && groups[i] == SkinGroups::unused) {
            // Keep addressing stable even for zero-weight lanes that load row zero.
            std::fill_n(rows.data() + 3 * i, 3, Vector4{});
            continue;
        }
        if (!poses.valid[i]) {
            // Sparse pose plans skip unused slots. Preserve their indices and
            // never read the scratch matrix left by an earlier renderer.
            if (!packed || packed->uses_bone(i)) return false;
            std::fill_n(rows.data() + 3 * i, 3, Vector4{});
            continue;
        }
        const auto& a = poses.poses[i];
        const float* m = a.m;
        if (known_affine) {
            if (!std::isfinite(m[0]) || !std::isfinite(m[1]) || !std::isfinite(m[2]) ||
                !std::isfinite(m[4]) || !std::isfinite(m[5]) || !std::isfinite(m[6]) ||
                !std::isfinite(m[8]) || !std::isfinite(m[9]) || !std::isfinite(m[10]) ||
                !std::isfinite(m[12]) || !std::isfinite(m[13]) || !std::isfinite(m[14]))
                return false;
        } else {
            for (float v : a.m) if (!std::isfinite(v)) return false;
            if (!is_affine_row3(m)) return false;
        }
        if (need_normals) {
            // Single-pass 3x3 orthogonality & uniform-scale check per bone, plus exact
            // group-wide [min..max] scale-range validation (so M^-T = (1 / scale^2) * M
            // cancels identically on normalization within each connected influence group).
            const float d00 = m[0] * m[0] + m[1] * m[1] + m[2] * m[2];
            if (!(d00 >= 1e-6f && d00 <= 1e6f)) return false;
            const float d11 = m[4] * m[4] + m[5] * m[5] + m[6] * m[6];
            const float d22 = m[8] * m[8] + m[9] * m[9] + m[10] * m[10];
            const float local_tol = 1e-4f * d00;
            const float d01 = m[0] * m[4] + m[1] * m[5] + m[2] * m[6];
            const float d02 = m[0] * m[8] + m[1] * m[9] + m[2] * m[10];
            const float d12 = m[4] * m[8] + m[5] * m[9] + m[6] * m[10];
            if (std::fabs(d11 - d00) > local_tol || std::fabs(d22 - d00) > local_tol ||
                std::fabs(d01) > local_tol || std::fabs(d02) > local_tol || std::fabs(d12) > local_tol)
                return false;
            const uint16_t gid = groups ? groups[i] : 0u;
            ScaleRange& range = scales[gid];
            if (!range.valid) {
                range = {d00, d00, true};
            } else {
                range.min = std::min(range.min, d00);
                range.max = std::max(range.max, d00);
                if (range.max - range.min > 1e-4f * range.min) {
                    // M^-T = M / scale^2 for each orthogonal, uniformly scaled bone.
                    // Only opted-in shaders apply this before blending normals.
                    if (!needs_scaled) return false;
                    *needs_scaled = true;
                }
            }
        }
        have_pose = true;
        rows[i * 3 + 0] = {m[0], m[4], m[8], m[12]};
        rows[i * 3 + 1] = {m[1], m[5], m[9], m[13]};
        rows[i * 3 + 2] = {m[2], m[6], m[10], m[14]};
    }
    return have_pose;
}

}  // namespace

bool pack_skin_palette(const Mesh& mesh, const SkinBonePoses& poses, std::vector<Vector4>& rows,
                       bool need_normals, bool* needs_scaled) {
    if (needs_scaled) *needs_scaled = false;
    const auto packed = poses.sparse ? packed_skin_cache().get_or_build(mesh) : nullptr;
    if (pack_skin_palette_with_packed(packed.get(), poses, rows, need_normals, nullptr)) return true;
    if (!need_normals) return false;
    const size_t n = poses.poses.size();
    if (n && n <= 256 && n == poses.valid.size() && n == mesh.bind_poses().size()) {
        const auto groups = get_skin_groups(mesh);
        if (groups && groups->group.size() == n &&
            pack_skin_palette_with_packed(packed.get(), poses, rows, true, needs_scaled, groups->group.data()))
            return true;
    }
    if (needs_scaled && pack_skin_palette_with_packed(packed.get(), poses, rows, true, needs_scaled)) return true;
    return false;
}

float skin_pose_epsilon() {
    if (g_skin_pose_eps_override >= 0.0f) return g_skin_pose_eps_override;
    static const float env_eps = []() -> float {
        const char* s = std::getenv("RADICAL_SKIN_POSE_EPS");
        if (!s || !*s) return 0.0f;
        char* end = nullptr;
        const float v = std::strtof(s, &end);
        if (end == s || !std::isfinite(v) || v < 0.0f) return 0.0f;
        return v;
    }();
    return env_eps;
}

void set_skin_pose_epsilon_for_test(float eps) {
    g_skin_pose_eps_override = (std::isfinite(eps) && eps >= 0.0f) ? eps : -1.0f;
}

void forget_mesh_skin_cache(const Mesh* mesh) {
    if (mesh) {
        packed_skin_cache().erase(mesh);
        skin_groups().erase(mesh);
    }
}

void forget_skinned_renderer_cache(const SkinnedMeshRenderer* skin) {
    if (skin) bone_resolve_cache().erase(skin);
}

bool check_skin_bones_unchanged(const Mesh& mesh, const SkinnedMeshRenderer& skin, uint64_t bone_hash,
                                uint32_t root_world_ver, detail::TransformWorldCache* tcache,
                                const SkinBoneWorldStamp& stamp) {
    if (!tcache || !stamp.valid || root_world_ver == 0u ||
        stamp.tcache_epoch != tcache->tcache_epoch)
        return false;
    const size_t count = std::min(mesh.bind_poses().size(), skin.bone_ids.size());
    if (count == 0) return false;
    const uint64_t g_epoch = cull_retire_epoch();
    if (stamp.graveyard_epoch != g_epoch) return false;
    if (bone_hash == 0) bone_hash = skin.bone_ids_hash();
    CachedBonePtrs& cached = bone_resolve_cache().lookup(&skin);
    if (cached.graveyard_epoch != g_epoch || cached.bone_count != skin.bone_ids.size() ||
        cached.bone_hash != bone_hash || cached.ptrs.size() < count)
        return false;
    if (stamp.local_plan) {
        const LocalPlan& plan = cached.plan;
        return plan.id == stamp.local_plan && plan.mesh == &mesh && plan.revision == mesh.revision() &&
               plan.creation == mesh.creation &&
               plan.rig->root == local_root(skin, tcache, root_world_ver, nullptr) &&
               stamp.local_versions.size() == plan.order.size() && local_nodes_valid(plan, &stamp);
    }
    if (stamp.root_world_ver != root_world_ver || stamp.bone_world_vers.size() != count) return false;
    const auto packed = stamp.sparse ? packed_skin_cache().get_or_build(mesh) : nullptr;
    if (stamp.sparse && !packed) return false;
    const uint32_t* prev_vers = stamp.bone_world_vers.data();
    Transform* const* ptrs = cached.ptrs.data();
    const int32_t* bids = skin.bone_ids.data();
    for (size_t i = 0; i < count; ++i) {
        if (packed && !packed->uses_bone(i)) continue;
        Transform* t = ptrs[i];
        const int32_t want_id = bids[i];
        if (want_id == 0) {
            if (prev_vers[i] != 0u) return false;
            continue;
        }
        if (!t || t->is_destroyed() || t->instance_id != want_id) {
            // Re-resolve lazily: if still missing and previously missing (0), unchanged; otherwise bail out.
            t = fast_object_cast<Transform>(find_object(want_id));
            if (t) t->mark_cull_bound();
            if (cached.ptrs[i] != t) cached.plan = {};
            cached.ptrs[i] = t;
            if (!t || t->is_destroyed()) {
                if (prev_vers[i] != 0u) return false;
                continue;
            }
            return false;
        }
        const uint32_t wver = tcache->world_ver_at(tcache->resolve_idx(t));
        if (wver == 0u || wver != prev_vers[i]) return false;
    }
    return true;
}

namespace {

uint64_t pose_batch = 0;
size_t last_pose_groups = 0;

// Resolve caches, pre-size all destinations and handle fallback rigs on the render thread.
bool prepare_pose(PoseWork& work, const Mesh& mesh, const SkinnedMeshRenderer& skin, const Matrix4& world,
                  SkinBonePoses& out, detail::TransformWorldCache* tcache, uint64_t precomputed_bone_hash,
                  uint32_t root_world_ver, SkinBoneWorldStamp* out_stamp) {
    const auto& binds = mesh.bind_poses();
    const size_t count = std::min(binds.size(), skin.bone_ids.size());
    const MeshBlob *positions = mesh.channel(0), *indices = mesh.channel(13);
    if (!positions || !indices || !count || !mesh.vertex_count() || !mesh.has_cpu_data()) return false;

    const uint64_t g_epoch = cull_retire_epoch();
    const uint64_t bhash = precomputed_bone_hash ? precomputed_bone_hash : skin.bone_ids_hash();
    CachedBonePtrs& cached = bone_resolve_cache().lookup(&skin);
    ensure_bone_ptrs(cached, skin, count, bhash, g_epoch);

    const bool record_stamp = out_stamp && tcache && root_world_ver;
    if (out_stamp) {
        out_stamp->valid = record_stamp;
        out_stamp->sparse = false;
        out_stamp->local_plan = 0;
        out_stamp->tcache_epoch = tcache ? tcache->tcache_epoch : 0;
        out_stamp->root_world_ver = root_world_ver;
        out_stamp->graveyard_epoch = g_epoch;
    }
    out.poses.resize(count);
    out.valid.resize(count);
    out.all_affine_row3 = true;
    out.sparse = false;
    if (const Transform* root = local_root(skin, tcache, root_world_ver, &world)) {
        if (auto* plan = local_plan(cached, root, mesh, count)) {
            // Parts submitted separately in the same transform generation can
            // reuse these matrices too. No worker reads the global generation.
            plan->rig->transform_gen = transform_change_generation();
            out.sparse = plan->outputs.size() != count;
            if (out.sparse) std::fill(out.valid.begin(), out.valid.end(), 0);
            if (out_stamp) {
                out_stamp->local_plan = plan->id;
                out_stamp->local_versions.resize(plan->order.size());
            }
            work.plan = plan;
            work.binds = binds.data();
            work.poses = &out;
            work.stamp = out_stamp;
            if (out.sparse) work.packed = packed_skin_cache().get_or_build(mesh);
            return true;
        }
    }
    if (record_stamp) out_stamp->bone_world_vers.resize(count);
    const auto packed = packed_skin_cache().get_or_build(mesh);
    work.packed = packed;

    // Bind poses map mesh space into each joint's space. Cancel the object matrix that the
    // material will apply, so a moving root (even one outside the renderer) is applied once.
    SkinPoseFrameCache& fcache = skin_pose_frame_cache();
    uint64_t root_hash = 0;
    const Matrix4 local = fcache.get_root_inv(world, root_hash);
    const bool use_bone_cache = (tcache != nullptr && root_world_ver != 0u);
    const uint32_t bone_gen = use_bone_cache ? fcache.sync_bone_epoch(tcache, g_epoch) : 0u;
    for (size_t i = 0; i < count; ++i) {
        if (packed && !packed->uses_bone(i)) {
            out.sparse = true;
            out.valid[i] = 0;
            if (record_stamp) out_stamp->bone_world_vers[i] = 0u;
            continue;
        }
        Transform* t = resolve_bone_at(cached, skin, i);
        if (!t) {
            out.poses[i] = Matrix4{};
            out.valid[i] = 0;
            if (record_stamp) out_stamp->bone_world_vers[i] = 0u;
            continue;
        }
        if (use_bone_cache) {
            if (const auto* hit = fcache.find_bone(bone_gen, root_world_ver, root_hash, t)) {
                out.poses[i] = hit->local_bw.mul_affine(binds[i]);
                if (record_stamp) out_stamp->bone_world_vers[i] = hit->bone_world_ver;
            } else {
                const uint32_t bslot = tcache->resolve_idx(t);
                const Matrix4 local_bw = local.mul_affine(tcache->world_at(bslot));
                const uint32_t bw_ver = tcache->world_ver_at(bslot);
                fcache.store_bone(bone_gen, root_world_ver, root_hash, t, bw_ver, local_bw);
                out.poses[i] = local_bw.mul_affine(binds[i]);
                if (record_stamp) out_stamp->bone_world_vers[i] = bw_ver;
            }
        } else if (tcache) {
            const uint32_t bslot = tcache->resolve_idx(t);
            const Matrix4& bw = tcache->world_at(bslot);
            out.poses[i] = local.mul_affine(bw).mul_affine(binds[i]);
            if (record_stamp) out_stamp->bone_world_vers[i] = tcache->world_ver_at(bslot);
        } else {
            const Matrix4 bw = transform_local_to_world(t);
            out.poses[i] = local.mul_affine(bw).mul_affine(binds[i]);
        }
        out.all_affine_row3 &= affine_row3(out.poses[i]);
        out.valid[i] = 1;
    }
    if (record_stamp) out_stamp->sparse = out.sparse;
    return true;
}

void finish_pose(const PoseWork& work) {
    auto& job = *work.job;
    job.unchanged = job.previous && job.previous->matches(job.poses, work.epsilon);
    if (job.pack_palette && job.palette_rows) {
        job.palette_needs_scaled = false;
        const uint16_t* grp =
            (work.groups && work.groups->group.size() == job.poses.poses.size()) ? work.groups->group.data() : nullptr;
        job.palette_ok =
            pack_skin_palette_with_packed(work.packed.get(), job.poses, *job.palette_rows, true,
                                          job.allow_scaled_palette ? &job.palette_needs_scaled : nullptr, grp);
        return;
    }
    if (job.unchanged && job.can_reuse) return;
    job.normals.inv_scale = 1;
    job.normals.kind = work.normals
        ? prepare_normal_matrices(job.poses, job.normals.matrices, job.normals.inv_scale)
        : OrthoKind::Orthonormal;
}

void evaluate_group(void* data, size_t index, uint32_t) {
    for (auto* work = static_cast<PoseWork**>(data)[index]; work; work = work->next) {
        evaluate_local(*work);
        finish_pose(*work);
    }
}

}  // namespace

bool compute_skin_bone_poses(const Mesh& mesh, const SkinnedMeshRenderer& skin, const Matrix4& world,
                             SkinBonePoses& out, detail::TransformWorldCache* tcache,
                             uint64_t precomputed_bone_hash, uint32_t root_world_ver,
                             SkinBoneWorldStamp* out_stamp) {
    PoseWork work{};
    if (!prepare_pose(work, mesh, skin, world, out, tcache, precomputed_bone_hash, root_world_ver, out_stamp))
        return false;
    if (work.plan) evaluate_local(work);
    return true;
}

size_t detail::skin_pose_groups_for_test() { return last_pose_groups; }
uint64_t detail::packed_skin_worker_lookups_for_test() {
    return g_packed_skin_worker_lookups.load(std::memory_order_relaxed);
}

void detail::prepare_skin_poses(SkinPoseJob** jobs, size_t count, TransformWorldCache* tcache) {
    static std::vector<PoseWork> work;
    static std::vector<PoseWork*> groups;
    static std::vector<uint32_t> group_cost;
    work.resize(count);
    groups.clear();
    group_cost.clear();
    const uint64_t batch = ++pose_batch;
    const float epsilon = skin_pose_epsilon();
    for (size_t i = 0; i < count; ++i) {
        auto& job = *jobs[i];
        auto& w = work[i];
        w = {};
        job.success = prepare_pose(w, *job.mesh, *job.skin, job.world, job.poses, tcache,
                                   job.skin->bone_ids_hash(), job.root_world_ver, &job.stamp);
        if (!job.success) continue;
        w.job = &job;
        w.epsilon = epsilon;
        w.normals = !job.skip_normals && job.mesh->channel(1) != nullptr;
        if (w.normals) job.normals.matrices.resize(job.poses.poses.size());
        if (job.pack_palette && job.palette_rows) {
            job.palette_ok = false;
            job.palette_needs_scaled = false;
            job.palette_rows->resize(3 * job.poses.poses.size());
            if (job.poses.poses.size() == job.mesh->bind_poses().size()) {
                w.groups = get_skin_groups(*job.mesh);
            }
        }
        if (!w.plan) {
            finish_pose(w);
            continue;
        }
        auto& rig = *w.plan->rig;
        if (rig.batch != batch) {
            rig.batch = batch;
            rig.group = groups.size();
            groups.push_back(nullptr);
            group_cost.push_back(0);
        }
        w.next = groups[rig.group];
        groups[rig.group] = &w;
        group_cost[rig.group] += uint32_t(w.plan->order.size() + w.plan->outputs.size());
    }
    last_pose_groups = groups.size();
    if (groups.size() > 1 && parallel_skin_enabled()) {
        // LPT-sort rig groups descending by bone count so multi-part rigs (e.g. 102-bone
        // shared skeletons) launch at t=0 rather than tail-straggling behind smaller rigs.
        for (size_t i = 1; i < groups.size(); ++i) {
            PoseWork* g = groups[i];
            const uint32_t c = group_cost[i];
            size_t j = i;
            while (j > 0 && group_cost[j - 1] < c) {
                groups[j] = groups[j - 1];
                group_cost[j] = group_cost[j - 1];
                --j;
            }
            groups[j] = g;
            group_cost[j] = c;
        }
        struct WorkerFlagGuard {
            WorkerFlagGuard() { g_in_skin_pose_workers.store(true, std::memory_order_release); }
            ~WorkerFlagGuard() { g_in_skin_pose_workers.store(false, std::memory_order_release); }
        } worker_guard;
        FrameWorkers::dispatch(groups.data(), groups.size(), evaluate_group);
    } else {
        for (size_t i = 0; i < groups.size(); ++i) evaluate_group(groups.data(), i, 0);
    }
    for (size_t i = 0; i < count; ++i) {
        work[i].packed.reset();
        work[i].groups.reset();
    }
}

void shutdown_skin_workers() {
    FrameWorkers::shutdown();
    std::vector<SkinChunk>().swap(chunks);
}

void detail::set_parallel_skin_for_test(int mode) { parallel_skin_override = mode; }
size_t detail::skin_worker_count_for_test() { return parallel_skin_enabled() ? FrameWorkers::count() : 0; }
size_t detail::skin_chunk_count_for_test() { return last_skin_chunks; }

uint32_t detail::skin_stride(const Mesh& mesh) {
    const MeshBlob* tangent = mesh.channel(2);
    return tangent && tangent->size ? sizeof(SkinnedVertex) : sizeof(SkinnedPosNormal);
}

void detail::skin_vertex_batch(SkinJob* jobs, size_t count, bool parallel) {
    static std::vector<PreparedSkin> prepared;
    if (prepared.size() < count) prepared.resize(count);
    size_t vertices = 0;
    last_skin_chunks = 0;
    for (size_t i = 0; i < count; ++i) {
        auto& in = jobs[i];
        auto& job = prepared[i];
        // Non-packed formats and missing joints use the existing serial fallback here.
        in.success = skin_stride(*in.mesh) == sizeof(SkinnedVertex)
            ? prepare_vertices(*in.mesh, *in.poses, reinterpret_cast<SkinnedVertex*>(in.output), job, in.normals)
            : prepare_vertices(*in.mesh, *in.poses, reinterpret_cast<SkinnedPosNormal*>(in.output), job, in.normals);
        if (job.packed) {
            vertices += job.packed->nv;
            last_skin_chunks += job.packed->chunk_offsets.size() - 1;
        }
    }
    if (parallel && vertices >= 1024 && last_skin_chunks >= 2 && parallel_skin_enabled()) {
        chunks.clear();
        chunks.reserve(last_skin_chunks);
        for (size_t i = 0; i < count; ++i) {
            const auto& job = prepared[i];
            if (!job.packed) continue;
            const auto& offsets = job.packed->chunk_offsets;
            for (size_t j = 1; j < offsets.size(); ++j)
                chunks.push_back({&job, offsets[j - 1], offsets[j]});
        }
        FrameWorkers::dispatch(chunks.data(), chunks.size(), [](void* data, size_t i, uint32_t) {
            const auto& c = static_cast<const SkinChunk*>(data)[i];
            c.job->execute(*c.job, c.first, c.end);
        });
    } else {
        for (size_t i = 0; i < count; ++i) {
            const auto& job = prepared[i];
            if (job.packed) job.execute(job, 0, uint32_t(job.packed->runs.size()));
        }
    }
    for (size_t i = 0; i < count; ++i) prepared[i].packed.reset();
}

template <typename OutVertex>
static bool skin_vertices_core(const Mesh& mesh, const SkinBonePoses& poses, OutVertex* out_v) {
    static profile::Counter* const counter = profile::counter("skin: cpu_skin_vertices");
    std::optional<profile::Scope> scope;
    if (profile::enabled()) scope.emplace(counter);
    static PreparedSkin serial;
    if (!prepare_vertices(mesh, poses, out_v, serial)) return false;
    if (serial.packed) {
        serial.execute(serial, 0, uint32_t(serial.packed->runs.size()));
        serial.packed.reset();
    }
    return true;
}

bool skin_vertices_packed(const Mesh& mesh, const SkinBonePoses& poses,
                          std::vector<uint8_t>& out_bytes, uint32_t& out_stride) {
    const size_t nv = size_t(std::max(0, mesh.vertex_count()));
    if (!nv || poses.poses.empty()) return false;
    out_stride = detail::skin_stride(mesh);
    out_bytes.resize(nv * out_stride);
    if (out_stride == sizeof(SkinnedVertex)) {
        return skin_vertices_core<SkinnedVertex>(mesh, poses, reinterpret_cast<SkinnedVertex*>(out_bytes.data()));
    }
    return skin_vertices_core<SkinnedPosNormal>(mesh, poses, reinterpret_cast<SkinnedPosNormal*>(out_bytes.data()));
}

bool skin_vertices(const Mesh& mesh, const SkinnedMeshRenderer& skin, const Matrix4& world,
                   std::vector<SkinnedVertex>& vertices, detail::TransformWorldCache* tcache) {
    static SkinBonePoses poses;
    if (!compute_skin_bone_poses(mesh, skin, world, poses, tcache)) return false;
    vertices.resize(size_t(mesh.vertex_count()));
    return skin_vertices_core<SkinnedVertex>(mesh, poses, vertices.data());
}

bool bake_skinned_mesh(const SkinnedMeshRenderer& skin, Mesh& dst, bool use_scale) {
    if (dst.is_destroyed() || !dst.readable) return false;
    Mesh* src = fast_object_cast<Mesh>(find_object(skin.mesh_id));
    if (!src || src->is_destroyed() || !src->ensure_cpu_data() || src->vertex_count() <= 0) return false;

    const int nv = src->vertex_count();
    const bool has_normals = src->has_channel(1);
    const bool has_tangents = src->has_channel(2);
    const Transform* tr = skin.game_object ? skin.game_object->transform() : nullptr;

    // use_scale=false cancels the renderer Transform's scale (matching Unity's default BakeMesh(mesh));
    // use_scale=true cancels only world position and rotation so Transform scale is baked into vertices.
    const Matrix4 world =
        tr ? (use_scale ? Matrix4::trs(tr->position(), tr->rotation(), {1.0f, 1.0f, 1.0f})
                        : transform_local_to_world(tr))
           : Matrix4::identity();

    std::vector<Vector3> positions(static_cast<size_t>(nv));
    std::vector<Vector3> normals;
    std::vector<Vector4> tangents;
    if (has_normals) normals.resize(size_t(nv));
    if (has_tangents) tangents.resize(size_t(nv));

    std::vector<SkinnedVertex> skinned;
    if (skin_vertices(*src, skin, world, skinned) && int(skinned.size()) == nv) {
        for (int i = 0; i < nv; ++i) {
            positions[size_t(i)] = skinned[size_t(i)].position;
            if (has_normals) normals[size_t(i)] = skinned[size_t(i)].normal;
            if (has_tangents) tangents[size_t(i)] = skinned[size_t(i)].tangent;
        }
    } else {
        std::vector<uint8_t> raw;
        if (!src->read_channel(0, gfx::AttribFormat::Float32, 3, raw) || raw.size() < size_t(nv) * sizeof(Vector3))
            return false;
        std::memcpy(positions.data(), raw.data(), size_t(nv) * sizeof(Vector3));
        const Vector3 scale = (use_scale && tr) ? tr->lossy_scale() : Vector3{1.0f, 1.0f, 1.0f};
        const bool apply_scale = use_scale && tr && (scale.x != 1.0f || scale.y != 1.0f || scale.z != 1.0f);
        if (apply_scale) {
            for (int i = 0; i < nv; ++i) {
                positions[size_t(i)].x *= scale.x;
                positions[size_t(i)].y *= scale.y;
                positions[size_t(i)].z *= scale.z;
            }
        }
        if (has_normals) {
            raw.clear();
            if (src->read_channel(1, gfx::AttribFormat::Float32, 3, raw) && raw.size() >= size_t(nv) * sizeof(Vector3)) {
                std::memcpy(normals.data(), raw.data(), size_t(nv) * sizeof(Vector3));
                if (apply_scale) {
                    const float ix = std::fabs(scale.x) > 1e-6f ? 1.0f / scale.x : 0.0f;
                    const float iy = std::fabs(scale.y) > 1e-6f ? 1.0f / scale.y : 0.0f;
                    const float iz = std::fabs(scale.z) > 1e-6f ? 1.0f / scale.z : 0.0f;
                    for (int i = 0; i < nv; ++i) {
                        Vector3 n = normals[size_t(i)];
                        normals[size_t(i)] = unit({n.x * ix, n.y * iy, n.z * iz});
                    }
                }
            }
        }
        if (has_tangents) {
            raw.clear();
            if (src->read_channel(2, gfx::AttribFormat::Float32, 4, raw) && raw.size() >= size_t(nv) * sizeof(Vector4)) {
                std::memcpy(tangents.data(), raw.data(), size_t(nv) * sizeof(Vector4));
                if (apply_scale) {
                    for (int i = 0; i < nv; ++i) {
                        Vector4 t = tangents[size_t(i)];
                        Vector3 d = unit({t.x * scale.x, t.y * scale.y, t.z * scale.z});
                        tangents[size_t(i)] = {d.x, d.y, d.z, t.w};
                    }
                }
            }
        }
    }

    // Snapshot non-deformed channels (Color, TexCoord0..7) and submeshes before clearing `dst`
    // so baking in place (`&dst == src`) preserves all source data.
    struct SavedChannel {
        int ch = 0;
        gfx::AttribFormat format = gfx::AttribFormat::Float32;
        int dim = 0;
        std::vector<uint8_t> data;
    };
    std::vector<SavedChannel> extra_channels;
    for (int ch = 3; ch <= 11; ++ch) {
        const MeshBlob* blob = src->channel(ch);
        if (!blob || blob->size == 0 || blob->dim == 0 || (blob->flags & MeshBlob::kNoCpuData)) continue;
        const uint8_t* ptr = blob->data();
        extra_channels.push_back({ch, blob->format, int(blob->dim), std::vector<uint8_t>(ptr, ptr + blob->size)});
    }

    struct SavedSubMesh {
        int topology = 0;
        int32_t base_vertex = 0;
        std::vector<uint32_t> indices;
    };
    const int sub_count = std::max(1, src->submesh_count());
    std::vector<SavedSubMesh> submeshes(static_cast<size_t>(sub_count));
    for (int s = 0; s < sub_count; ++s) {
        submeshes[size_t(s)].topology = src->topology(s);
        submeshes[size_t(s)].base_vertex = src->base_vertex(s);
        (void)src->read_indices(s, false, submeshes[size_t(s)].indices);
    }

    dst.clear(false);
    dst.set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(positions.data()), nv, false);
    if (has_normals) {
        dst.set_channel(1, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(normals.data()), nv, false);
    }
    if (has_tangents) {
        dst.set_channel(2, gfx::AttribFormat::Float32, 4, reinterpret_cast<const uint8_t*>(tangents.data()), nv, false);
    }
    for (const SavedChannel& sc : extra_channels) {
        dst.set_channel(sc.ch, sc.format, sc.dim, sc.data.data(), nv, false);
    }
    dst.set_submesh_count(sub_count);
    for (int s = 0; s < sub_count; ++s) {
        const SavedSubMesh& sm = submeshes[size_t(s)];
        dst.set_indices(s, sm.topology, sm.indices.data(), int(sm.indices.size()), false, sm.base_vertex);
    }
    dst.recalculate_bounds();
    return true;
}

}  // namespace radical::render

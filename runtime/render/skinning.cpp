#include "render/skinning.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <optional>
#include <type_traits>

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#define RADICAL_SKIN_NEON 1
#else
#define RADICAL_SKIN_NEON 0
#endif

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

// Checks whether every valid bone pose is affine + uniform-orthogonal with a shared positive scale.
// If so, returns true without touching `norm_mats` (normal skinning reuses `poses.poses` directly).
// Otherwise computes inverse-transpose 3x3 normal matrices into `norm_mats` and returns false.
bool prepare_normal_matrices(const SkinBonePoses& poses, std::vector<Matrix4>& norm_mats) {
    const size_t count = poses.poses.size();
    float ref_s2 = 1.0f;
    bool has_ref = false;
    bool all_uniform_ortho = true;
    for (size_t i = 0; i < count; ++i) {
        if (!poses.valid[i]) continue;
        const float* m = poses.poses[i].m;
        if (!(m[3] == 0.0f && m[7] == 0.0f && m[11] == 0.0f && m[15] == 1.0f &&
              is_uniform_orthogonal_3x3(m, ref_s2, has_ref))) {
            all_uniform_ortho = false;
            break;
        }
    }
    if (all_uniform_ortho) return true;

    norm_mats.assign(count, Matrix4{});
    for (size_t i = 0; i < count; ++i) {
        if (!poses.valid[i]) continue;
        const float* m = poses.poses[i].m;
        Matrix4& nm = norm_mats[i];
        if (m[3] == 0.0f && m[7] == 0.0f && m[11] == 0.0f && m[15] == 1.0f) {
            float bone_s2 = 1.0f;
            bool bone_has_ref = false;
            if (is_uniform_orthogonal_3x3(m, bone_s2, bone_has_ref)) {
                if (std::fabs(bone_s2 - 1.0f) <= 1e-4f) {
                    nm = poses.poses[i];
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
    return false;
}

template <typename OutVertex>
bool skin_vertices_core(const Mesh& mesh, const SkinBonePoses& poses, OutVertex* out_v) {
    static profile::Counter* const c_skin_cpu = profile::counter("skin: cpu_skin_vertices");
    std::optional<profile::Scope> sc_skin_cpu;
    if (profile::enabled()) sc_skin_cpu.emplace(c_skin_cpu);

    const size_t count = poses.poses.size();
    const MeshBlob *positions = mesh.channel(0), *normals = mesh.channel(1), *tangents = mesh.channel(2);
    const MeshBlob *weights = mesh.channel(12), *indices = mesh.channel(13);
    if (!positions || !indices || !count || !mesh.vertex_count() || !mesh.has_cpu_data()) return false;

    const bool has_tangents = (tangents && tangents->size > 0);
    static std::vector<Matrix4> norm_mats;
    const bool all_uniform_ortho = normals ? prepare_normal_matrices(poses, norm_mats) : true;
    const Matrix4* pose_m = poses.poses.data();
    const Matrix4* norm_m = all_uniform_ortho ? pose_m : norm_mats.data();
    const uint8_t* valid_b = poses.valid.data();

    const size_t nv = size_t(mesh.vertex_count());
    const int idim = indices->dim;
    const int wdim = weights ? weights->dim : 0;
    const bool fast_pos = (positions->format == gfx::AttribFormat::Float32 && positions->dim == 3);
    const bool fast_nrm = (normals && normals->format == gfx::AttribFormat::Float32 && normals->dim == 3);
    const bool fast_tan = (has_tangents && tangents->format == gfx::AttribFormat::Float32 && tangents->dim == 4);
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

void Mesh::set_bone_bounds(const std::vector<BoneBounds>& bounds) {
    if (bounds.size() != bind_poses().size()) return;
    extra().bone_bounds = bounds;
    extra().bone_bounds_revision = revision();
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

// Union in the requested space. Rotating an already merged local box would inflate it.
bool pose_bounds(const SkinnedMeshRenderer& skin, bool local, Vector3& center, Vector3& extents) {
    const Mesh* mesh = skin.active_mesh();
    if (!mesh || skin.bone_ids.empty()) return false;
    const auto& boxes = mesh->bone_bounds();
    const Matrix4 inverse = local ? transform_world_to_local(skin.render_transform()) : Matrix4::identity();
    BoneBounds result;
    bool any_bone = false;
    for (size_t i = 0; i < std::min(boxes.size(), skin.bone_ids.size()); ++i) {
        if (boxes[i].empty()) continue;
        auto* bone = fast_object_cast<Transform>(find_object(skin.bone_ids[i]));
        // Unity uses identity for a null slot but falls back to authored bounds without a rig.
        if (bone && bone->is_destroyed()) bone = nullptr;
        any_bone |= bone != nullptr;
        const Matrix4 world = transform_local_to_world(bone);
        Vector3 c, e, tc, te;
        boxes[i].bounds(c, e);
        detail::transform_aabb(local ? inverse * world : world, c, e, tc, te);
        result.include(unity_math::sub(tc, te));
        result.include(unity_math::add(tc, te));
    }
    if (!any_bone || result.empty()) return false;
    result.bounds(center, extents);
    return true;
}

uint64_t root_version(const Transform* t) {
    uint64_t version = 0;
    for (; t; t = t->parent) version = std::max(version, t->transform_version);
    return version;
}

}  // namespace

void SkinnedMeshRenderer::compute_local_bounds(Vector3& center, Vector3& extents) const {
    if (update_when_offscreen && pose_bounds(*this, true, center, extents)) return;
    Renderer::compute_local_bounds(center, extents);
}

void SkinnedMeshRenderer::compute_world_bounds(Vector3& center, Vector3& extents) const {
    // Unity restores localBounds immediately on switching off, but a world box already
    // evaluated this frame remains observable until the next frame or a root transform change.
    if (!update_when_offscreen && dynamic_world_frame_ == frame_number() &&
        dynamic_root_version_ == root_version(render_transform())) {
        center = dynamic_center_;
        extents = dynamic_extents_;
        return;
    }
    if (update_when_offscreen && pose_bounds(*this, false, center, extents)) {
        dynamic_world_frame_ = frame_number();
        dynamic_root_version_ = root_version(render_transform());
        dynamic_center_ = center;
        dynamic_extents_ = extents;
        return;
    }
    Renderer::compute_world_bounds(center, extents);
}

int32_t Mesh::rigid_single_bone_index() const {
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
    auto* bone = fast_object_cast<Transform>(find_object(skin.bone_ids[size_t(bone_idx)]));
    if (!bone || bone->is_destroyed()) {
        out_world = world;
        return true;
    }
    const Matrix4& bw = tcache ? tcache->world_at(tcache->resolve_idx(bone)) : transform_local_to_world(bone);
    out_world = bw.mul_affine(mesh.bind_poses()[size_t(bone_idx)]);
    return true;
}

bool compute_skin_bone_poses(const Mesh& mesh, const SkinnedMeshRenderer& skin, const Matrix4& world,
                             SkinBonePoses& out, detail::TransformWorldCache* tcache) {
    const auto& binds = mesh.bind_poses();
    const size_t count = std::min(binds.size(), skin.bone_ids.size());
    const MeshBlob *positions = mesh.channel(0), *indices = mesh.channel(13);
    if (!positions || !indices || !count || !mesh.vertex_count() || !mesh.has_cpu_data()) return false;

    // Bind poses map mesh space into each joint's space. Cancel the object matrix that the
    // material will apply, so a moving root (even one outside the renderer) is applied once.
    const Matrix4 local = world.inverse();
    out.poses.resize(count);
    out.valid.resize(count);
    for (size_t i = 0; i < count; ++i) {
        auto* t = fast_object_cast<Transform>(find_object(skin.bone_ids[i]));
        if (!t || t->is_destroyed()) {
            out.poses[i] = Matrix4{};
            out.valid[i] = 0;
            continue;
        }
        const Matrix4& bw = tcache ? tcache->world_at(tcache->resolve_idx(t)) : transform_local_to_world(t);
        out.poses[i] = local.mul_affine(bw).mul_affine(binds[i]);
        out.valid[i] = 1;
    }
    return true;
}

bool skin_vertices_packed(const Mesh& mesh, const SkinBonePoses& poses,
                          std::vector<uint8_t>& out_bytes, uint32_t& out_stride) {
    const size_t nv = size_t(std::max(0, mesh.vertex_count()));
    if (!nv || poses.poses.empty()) return false;
    const MeshBlob* tangents = mesh.channel(2);
    const bool has_tangents = (tangents && tangents->size > 0);
    if (has_tangents) {
        out_stride = sizeof(SkinnedVertex);
        out_bytes.resize(nv * sizeof(SkinnedVertex));
        return skin_vertices_core<SkinnedVertex>(mesh, poses, reinterpret_cast<SkinnedVertex*>(out_bytes.data()));
    }
    out_stride = sizeof(SkinnedPosNormal);
    out_bytes.resize(nv * sizeof(SkinnedPosNormal));
    return skin_vertices_core<SkinnedPosNormal>(mesh, poses, reinterpret_cast<SkinnedPosNormal*>(out_bytes.data()));
}

bool skin_vertices(const Mesh& mesh, const SkinnedMeshRenderer& skin, const Matrix4& world,
                   std::vector<SkinnedVertex>& vertices, detail::TransformWorldCache* tcache) {
    static SkinBonePoses poses;
    if (!compute_skin_bone_poses(mesh, skin, world, poses, tcache)) return false;
    vertices.resize(size_t(mesh.vertex_count()));
    return skin_vertices_core<SkinnedVertex>(mesh, poses, vertices.data());
}

}  // namespace radical::render

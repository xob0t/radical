// How a draw's pass reaches the device: the constants it packs (built-ins, lights, material and global
// properties), the textures and state it binds, the pass prepared and sent (prepare_pass, draw_pass), a texture
// pack's per-draw substitution, and the compiled per-material draw plans and cached bindings behind
// submit_draw_call and friends.
#include "render/instancing.h"
#include "render/renderer.h"
#include "render/visibility.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <optional>
#include <strings.h>
#include <map>
#include <unordered_map>
#include <vector>

#include "assets/settings.h"
#include "core/env_switch.h"
#include "core/log.h"
#include "core/platform.h"
#include "core/profile.h"
#include "core/sha256.h"
#include "player/player.h"
#include "player/report.h"
#include "player/timing.h"
#include "render/camera.h"
#include "render/formats.h"
#include "render/geometry_pool.h"
#include "render/image.h"
#include "render/lighting.h"
#include "render/lightmap.h"
#include "render/material.h"
#include "render/ring_space.h"
#include "render/sprite.h"
#include "render/skinning.h"
#include "render/texture_pack.h"
#include "render/ui.h"
#include "scripting/icalls.h"
#include "render/renderer_internal.h"
#include "render/scene_internal.h"

#ifdef __vita__
#include "gfx/gxm/gxm.h"
#endif

namespace radical::render {

using namespace detail;

namespace detail {

const Builtins& builtins() {
    static Builtins b;
    return b;
}

}  // namespace detail

namespace {

// Unity's light uniforms, which the engine sets for ForwardBase and ForwardAdd passes from the lights that reach the
// object (render/lighting.h). Outside those passes they are ordinary properties.
struct LightIds {
    enum Kind : uint8_t {
        None = 0, LightPos0, LightColor0, WorldToLight, WorldToShadow, ShadowData, LightProjection, LightPositionRange,
        OcclusionMaskSelector, PosX, PosY, PosZ, Atten4, VertexColors,
        SHAr, SHAg, SHAb, SHBr, SHBg, SHBb, SHC,
    };
    int32_t tex0, tex_b0, shadow_map;
    std::vector<uint8_t> kinds;
    LightIds() {
        auto reg = [&](const char* name, Kind k) {
            const int32_t id = property_id(name);
            if (id < 0) return;
            if (size_t(id) >= kinds.size()) kinds.resize(size_t(id) + 1, None);
            kinds[size_t(id)] = k;
        };
        reg("_WorldSpaceLightPos0", LightPos0);
        reg("_LightColor0", LightColor0);
        reg("unity_WorldToLight", WorldToLight);
        reg("unity_WorldToShadow", WorldToShadow);
        reg("_LightShadowData", ShadowData);
        reg("_LightProjectionParams", LightProjection);
#ifndef __vita__
        reg("_LightPositionRange", LightPositionRange);
#endif
        shadow_map = property_id("_ShadowMapTexture");
        reg("_LightMatrix0", WorldToLight);
        reg("unity_OcclusionMaskSelector", OcclusionMaskSelector);
        reg("unity_4LightPosX0", PosX);
        reg("unity_4LightPosY0", PosY);
        reg("unity_4LightPosZ0", PosZ);
        reg("unity_4LightAtten0", Atten4);
        reg("unity_LightColor", VertexColors);
        reg("unity_SHAr", SHAr);
        reg("unity_SHAg", SHAg);
        reg("unity_SHAb", SHAb);
        reg("unity_SHBr", SHBr);
        reg("unity_SHBg", SHBg);
        reg("unity_SHBb", SHBb);
        reg("unity_SHC", SHC);
        tex0 = property_id("_LightTexture0");
        tex_b0 = property_id("_LightTextureB0");
    }
    uint8_t kind_of(int32_t id) const { return (id >= 0 && size_t(id) < kinds.size()) ? kinds[size_t(id)] : uint8_t(None); }
};
const LightIds& light_ids() {
    static LightIds ids;
    return ids;
}

// The light block of the lit pass being drawn (render/lighting.h), including ambient for PrePassFinal.
const LightBlock* g_lit_block = nullptr;
const LightBlock kNoLights{};
// True while drawing a ForwardAdd pass clipped to its light's projected screen-space scissor rect.
bool g_light_scissor_active = false;
// True while draw_pass is binding a ForwardAdd pass for a spot light with a custom cookie texture.
bool g_lit_spot_cookie = false;

gfx::Viewport active_device_viewport(const CamEnv& cam) {
    const Rect r = pixel_viewport();
    if (r.width <= 0.0f || r.height <= 0.0f) return {0, 0, cam.target_w, cam.target_h};
    gfx::Viewport v;
    v.x = int(r.x);
    v.width = int(r.width);
    v.height = int(r.height);
    const int y = int(r.y);
    v.y = cam.into_texture ? y : cam.target_h - y - v.height;
    return v;
}

bool is_light_texture(int32_t prop) {
    const auto& ids = light_ids();
    return prop >= 0 && (prop == ids.tex0 || prop == ids.tex_b0 || prop == ids.shadow_map);
}

// Cached light assignments are shared by renderers with the same bounds.
// Shadow reception belongs to the current renderer and camera.
AddKind forward_kind(const ObjectLights& lights, uint32_t i, const Material* material) {
#ifndef __vita__
    // Unity 2020 ForwardAdd uses local shadow variants only in the opaque
    // queue range, even for materials with custom depth writes or blending.
    const LightBlock* block = lights.add[i];
    if (block->shadow_depth && material->queue() <= 2500) {
        const LightTarget* target = light_target();
        if (target && (target->renderer ? target->renderer->receive_shadows : target->receive_shadows)) {
            const uint32_t mask = target->renderer ? target->renderer->rendering_layer_mask : 1u;
            if (mask & block->spot_shadow_mask) {
                if (lights.add_kind[i] == AddKind::PointCookie) return AddKind::PointCookieShadow;
                if (lights.add_kind[i] == AddKind::Point) return AddKind::PointShadow;
                if (lights.add_kind[i] == AddKind::Spot || lights.add_kind[i] == AddKind::SpotCookie)
                    return AddKind::SpotShadow;
            }
        }
    }
#endif
    return lights.add_kind[i];
}

void append_add_keywords(std::vector<std::string>& keywords, AddKind kind) {
    keywords.emplace_back(add_kind_keyword(kind));
    if (kind == AddKind::SpotShadow) keywords.emplace_back("SHADOWS_DEPTH");
    if (kind == AddKind::PointShadow || kind == AddKind::PointCookieShadow) keywords.emplace_back("SHADOWS_CUBE");
}

// Computes whether one ForwardAdd light pass needs screen-space scissoring; returns false if the light
// projects wholly outside the active viewport so the caller can skip the draw.
bool compute_forward_add_scissor(const ObjectLights& ol, uint32_t i, const CamEnv& cam, bool& out_clipped,
                                 gfx::Viewport& out_rect) {
    out_clipped = false;
    if (!light_scissor_enabled() || !ol.add_light_index || ol.add_kind[i] == AddKind::Directional ||
        ol.add_kind[i] == AddKind::DirectionalCookie)
        return true;
    gfx::Device* dev = device();
    if (!dev || cam.target_w <= 0 || cam.target_h <= 0) return true;
    const gfx::Viewport vp = active_device_viewport(cam);
    const LightScissorResult sc = forward_add_light_scissor(ol.add_light_index[i], cam.view, cam.proj_gpu, cam.vp, vp,
                                                            cam.target_w, cam.target_h, cam.gl_ver);
    if (sc.kind == LightScissorKind::Empty) return false;
    if (sc.kind == LightScissorKind::Clipped) {
        out_clipped = true;
        out_rect = sc.rect;
    }
    return true;
}

// Applies the screen-space scissor rect for one ForwardAdd light pass; returns false if the light projects
// wholly outside the active viewport so the caller can skip the draw.
bool begin_forward_add_scissor(const ObjectLights& ol, uint32_t i, const CamEnv& cam,
                               gfx::Viewport* volume = nullptr) {
    g_light_scissor_active = false;
    bool clipped = false;
    gfx::Viewport rect{};
    if (!compute_forward_add_scissor(ol, i, cam, clipped, rect)) return false;
    if (clipped) {
        if (gfx::Device* dev = device()) dev->set_scissor(rect);
        g_light_scissor_active = true;
        if (volume) *volume = rect;
    }
    return true;
}

// _LightTexture0 / _LightTextureB0 of the lit pass being drawn, or null for any other texture.
bool light_texture(int32_t prop, const LightBlock& b, const gfx::Program* program, int slot,
                   gfx::Texture*& tex, gfx::Sampler& smp) {
    const LightIds& ids = light_ids();
    if (prop < 0) return false;
    if (prop == ids.tex0) {
        tex = b.texture0(program, slot);
        smp = b.sampler0;
        return true;
    }
#ifndef __vita__
    if (prop == ids.shadow_map && b.shadow_depth) {
        tex = b.shadow_depth;
        smp = {gfx::Filter::CompareBilinear, gfx::Wrap::Clamp, gfx::Wrap::Clamp};
        return true;
    }
#endif
    if (prop == ids.tex_b0) {
        tex = b.tex_b0;
        smp = b.sampler_b0;
        return true;
    }
    return false;
}

// "_MainTex_ST" and friends: values derived from a texture property.
struct Derived {
    enum Kind : uint8_t { None, ST, TexelSize, HDR } kind = None;
    uint8_t resolved = 0;
    int32_t base = -1;
};
const Derived& derived(int32_t id) {
    static std::vector<Derived> cache;
    static const Derived kEmpty{};
    if (id < 0) return kEmpty;
    if (size_t(id) < cache.size() && cache[size_t(id)].resolved) return cache[size_t(id)];
    if (size_t(id) >= cache.size()) cache.resize(size_t(id) + 1);
    Derived d;
    d.resolved = 1;
    const std::string& n = property_name(id);
    auto ends = [&](const char* s) {
        size_t l = std::strlen(s);
        return n.size() > l && n.compare(n.size() - l, l, s) == 0;
    };
    if (ends("_ST")) {
        d.kind = Derived::ST;
        d.base = property_id(n.substr(0, n.size() - 3));
    } else if (ends("_TexelSize")) {
        d.kind = Derived::TexelSize;
        d.base = property_id(n.substr(0, n.size() - 10));
    } else if (ends("_HDR")) {
        d.kind = Derived::HDR;
        d.base = property_id(n.substr(0, n.size() - 4));
    }
    cache[size_t(id)] = d;
    return cache[size_t(id)];
}

const PropValue* lookup(int32_t id, const Props& p) {
    if (p.mpb)
        if (const PropValue* v = p.mpb->find(id)) return v;
    if (p.material)
        if (const PropValue* v = p.material->find(id)) return v;
    return global_properties().find(id);
}

}  // namespace

namespace detail {

const CamEnv kDefaultCamEnv{};

}  // namespace detail

namespace {

const CamEnv& current_cam_env() {
    static CamEnv s_cam;
    static bool s_want_hdr_allow = false;
    const bool gl_changed = (s_cam.gl_ver != g_gl_ver);
    const bool cam_changed = (s_cam.camera != g_current);
    const bool cur_allow_hdr = (g_current && g_current->allow_hdr);
    if (gl_changed) {
        s_cam.gl_ver = g_gl_ver;
        s_cam.view = g_gl.view;
        s_cam.proj_gl = g_gl.proj;
        s_cam.into_texture = g_target_is_texture;
        s_cam.proj_gpu = gpu_projection(g_gl.proj, g_target_is_texture);
        s_cam.vp = s_cam.proj_gpu * g_gl.view;
        s_cam.has_inv_v = false;
        s_cam.has_inv_proj_gl = false;
        s_cam.target_w = g_target_w;
        s_cam.target_h = g_target_h;
        s_cam.camera = g_current;
    }
    if (gl_changed || cam_changed || s_want_hdr_allow != cur_allow_hdr) {
        s_want_hdr_allow = cur_allow_hdr;
        s_cam.want_hdr = cur_allow_hdr && camera_effect_format(g_current) != fmt::R8G8B8A8_UNorm;
    }
    const uint64_t tgen = transform_change_generation();
    if (gl_changed || cam_changed || s_cam.camera_pos_tgen != tgen) {
        s_cam.camera = g_current;
        s_cam.camera_pos_tgen = tgen;
        Vector3 p{0, 0, 0};
        if (s_cam.camera && !s_cam.camera->is_destroyed()) {
            // A custom worldToCameraMatrix can place the eye independently of the Transform.
            if (s_cam.camera->has_custom_world_to_camera) {
                const Matrix4 inv = s_cam.camera->custom_world_to_camera.inverse();
                p = {inv.m[12], inv.m[13], inv.m[14]};
            } else if (s_cam.camera->game_object && s_cam.camera->game_object->transform()) {
                p = s_cam.camera->game_object->transform()->position();
            }
        }
        if (s_cam.camera_pos_ver == 0 || std::memcmp(&s_cam.camera_pos, &p, sizeof(p)) != 0) {
            s_cam.camera_pos = p;
            ++s_cam.camera_pos_ver;
        }
    }
    return s_cam;
}

}  // namespace

namespace detail {

DrawEnv make_env(const Matrix4& world) {
    const CamEnv& cam = current_cam_env();
    return {world, &cam, cam.into_texture, matrix_det3(world) < 0.0f};
}

}  // namespace detail

float shader_time() { return float(player::state.time_since_level_load()); }

namespace {

enum FastPack : uint8_t {
    kPackGeneral = 0,
    kPackFloat1 = 1,
    kPackVec2 = 2,
    kPackVec3 = 3,
    kPackVec4 = 4,
    kPackMat4Col = 5,
    kPackMat4Row = 6,
};

void ensure_param_meta(const ProgramVariant& v) {
    if (v.param_meta_ready) return;
    const Builtins& bi = builtins();
    for (const CBLayout& cb : v.cbs) {
        if (cb.slot < 0 || cb.size <= 0) continue;
        const size_t sz = size_t(cb.size);
        for (const CBParam& cp : cb.params) {
            const uint8_t bk = bi.kind_of(cp.prop);
            cp.builtin_kind = bk;
            cp.light_kind = light_ids().kind_of(cp.prop);
            if (cp.light_kind)
                v.light_reads |= cp.light_kind >= LightIds::SHAr ? 2 : 1;
            if (bk == Builtins::None) {
                const Derived& d = derived(cp.prop);
                cp.derived_kind = uint8_t(d.kind);
                cp.derived_base = d.base;
            } else {
                cp.derived_kind = uint8_t(Derived::None);
                cp.derived_base = -1;
            }
            uint8_t fp = kPackGeneral;
            const bool integer = cp.type == 1 || cp.type == 2 || cp.type == 5;
            if (!integer && cp.array_size <= 1 && cp.offset >= 0 && size_t(cp.offset) < sz) {
                const size_t room = sz - size_t(cp.offset);
                if (!cp.matrix) {
                    const int w = std::clamp(cp.rows, 1, 4);
                    if (size_t(w) * 4 <= room) fp = uint8_t(w);
                } else {
                    const int rows = cp.rows > 0 ? std::min(cp.rows, 4) : 4;
                    const int cols = cp.columns > 0 ? std::min(cp.columns, 4) : 4;
                    if (rows == 4 && cols == 4 && room >= 64) {
                        fp = cp.row_major ? kPackMat4Row : kPackMat4Col;
                    }
                }
            }
            cp.fast_pack = fp;
        }
    }
    for (const TexBinding& tb : v.textures)
        if (is_light_texture(tb.prop)) v.light_reads |= 4;
    v.param_meta_ready = true;
}

// What a pass's programs, as selected, read of the light inputs (ProgramVariant::light_reads).
uint8_t light_reads_of(const ProgramVariant* vs, const ProgramVariant* ps) {
    uint8_t r = 0;
    for (const ProgramVariant* v : {vs, ps})
        if (v) {
            ensure_param_meta(*v);
            r |= v->light_reads;
        }
    return r;
}

// The keywords Unity's forward path enables for a ForwardBase pass of a renderer without lightmaps: DIRECTIONAL,
// LIGHTPROBE_SH (its ambient and SH lights come from the probe), and VERTEXLIGHT_ON when it has vertex lights.
void add_base_keywords(std::vector<std::string>& kw, bool vertex_lights) {
    kw.emplace_back("DIRECTIONAL");
    kw.emplace_back("LIGHTPROBE_SH");
    if (vertex_lights) kw.emplace_back("VERTEXLIGHT_ON");
}

constexpr uint8_t kHasAddPass = 0x80;

const ShaderPass* add_pass_of(const SubShader& sub);
void note_lit_shader(const ShaderData& sd, const ShaderPass& pass, uint8_t reads);

// What a ForwardBase pass reads of the light inputs as Unity's forward path draws it: its programs selected with the
// base keywords (with and without VERTEXLIGHT_ON), plus kHasAddPass when its shader has a ForwardAdd pass. 0: the pass
// is light-blind and draws as an unlit one.
uint8_t classify_lit_pass(const ShaderData& sd, const SubShader& sub, const ShaderPass& pass,
                          const std::vector<std::string>& keywords) {
    static std::vector<std::string> kw;
    uint8_t r = 0;
    for (bool vl : {false, true}) {
        kw.assign(keywords.begin(), keywords.end());
        add_base_keywords(kw, vl);
        r |= light_reads_of(select_variant(sd, pass.vs, kw), select_variant(sd, pass.ps, kw));
    }
    if (add_pass_of(sub)) r |= kHasAddPass;
    if (r) note_lit_shader(sd, pass, r);
    return r;
}

inline bool write_bytes_diff(uint8_t* dst, const void* src, size_t n) {
    if (std::memcmp(dst, src, n) == 0) return false;
    std::memcpy(dst, src, n);
    return true;
}

inline bool write_fast_vec(const CBParam& cp, const float v[4], uint8_t* buf, size_t size) {
    uint8_t* dst = buf + cp.offset;
    switch (cp.fast_pack) {
        case kPackFloat1: return write_bytes_diff(dst, v, 4);
        case kPackVec2: return write_bytes_diff(dst, v, 8);
        case kPackVec3: return write_bytes_diff(dst, v, 12);
        case kPackVec4: return write_bytes_diff(dst, v, 16);
        default: {
            float tmp[16] = {v[0], v[1], v[2], v[3]};
            pack_param(cp, tmp, 1, dst, size - size_t(cp.offset));
            return true;
        }
    }
}

inline bool write_fast_mat(const CBParam& cp, const float m[16], uint8_t* buf, size_t size) {
    uint8_t* dst = buf + cp.offset;
    if (cp.fast_pack == kPackMat4Col) return write_bytes_diff(dst, m, 64);
    if (cp.fast_pack == kPackMat4Row) {
        const float t[16] = {
            m[0], m[4], m[8],  m[12],
            m[1], m[5], m[9],  m[13],
            m[2], m[6], m[10], m[14],
            m[3], m[7], m[11], m[15],
        };
        return write_bytes_diff(dst, t, 64);
    }
    pack_param(cp, m, 1, dst, size - size_t(cp.offset));
    return true;
}

struct DrawMatrixScratch {
    // Each matrix is assigned in full before its has_* flag is set. Avoid clearing
    // three matrices for every pass, including passes that use a caller's scratch.
    Matrix4 mvp;
    Matrix4 mv;
    Matrix4 world_inv;
    const Matrix4* precomputed_inv = nullptr;
    detail::TransformWorldCache* tcache = nullptr;
    uint32_t world_idx = detail::TransformWorldCache::kInvalid;
    bool has_mvp = false;
    bool has_mv = false;
    bool has_inv = false;
    bool has_neg_det = false;
    bool neg_det = false;
};

inline bool world_has_neg_det(const Matrix4& world, bool world_is_identity, DrawMatrixScratch* scratch = nullptr) {
    if (world_is_identity) return false;
    if (scratch) {
        if (!scratch->has_neg_det) {
            scratch->neg_det = (scratch->tcache && scratch->world_idx != detail::TransformWorldCache::kInvalid)
                                   ? scratch->tcache->neg_det_at(scratch->world_idx)
                                   : (matrix_det3(world) < 0.0f);
            scratch->has_neg_det = true;
        }
        return scratch->neg_det;
    }
    return matrix_det3(world) < 0.0f;
}

struct CachedSinCosTime {
    uint32_t sin_t_bits = 0;
    uint32_t cos_t_bits = 0;
    bool has_sin = false;
    bool has_cos = false;
    float sin_v[4]{};
    float cos_v[4]{};
};

inline CachedSinCosTime& cached_sin_cos_time() {
    static CachedSinCosTime c;
    return c;
}

inline const float* eval_sin_time(float t) {
    uint32_t bits = 0;
    std::memcpy(&bits, &t, sizeof(bits));
    CachedSinCosTime& c = cached_sin_cos_time();
    if (!c.has_sin || c.sin_t_bits != bits) {
        c.sin_v[0] = std::sin(t / 8.0f);
        c.sin_v[1] = std::sin(t / 4.0f);
        c.sin_v[2] = std::sin(t / 2.0f);
        c.sin_v[3] = std::sin(t);
        c.sin_t_bits = bits;
        c.has_sin = true;
    }
    return c.sin_v;
}

inline const float* eval_cos_time(float t) {
    uint32_t bits = 0;
    std::memcpy(&bits, &t, sizeof(bits));
    CachedSinCosTime& c = cached_sin_cos_time();
    if (!c.has_cos || c.cos_t_bits != bits) {
        c.cos_v[0] = std::cos(t / 8.0f);
        c.cos_v[1] = std::cos(t / 4.0f);
        c.cos_v[2] = std::cos(t / 2.0f);
        c.cos_v[3] = std::cos(t);
        c.cos_t_bits = bits;
        c.has_cos = true;
    }
    return c.cos_v;
}

inline bool is_ambient_builtin(uint8_t kind) {
    return kind == Builtins::AmbientSky || kind == Builtins::AmbientEquator ||
           kind == Builtins::AmbientGround || kind == Builtins::LightModelAmbient;
}

inline bool write_ambient_builtin(uint8_t kind, const CBParam& cp, const FrameAmbient& fa, uint8_t* buf, size_t size) {
    if (cp.offset < 0 || size_t(cp.offset) >= size) return false;
    switch (kind) {
        case Builtins::AmbientSky: return write_fast_vec(cp, fa.sky, buf, size);
        case Builtins::AmbientEquator: return write_fast_vec(cp, fa.equator, buf, size);
        case Builtins::AmbientGround: return write_fast_vec(cp, fa.ground, buf, size);
        case Builtins::LightModelAmbient: return write_fast_vec(cp, fa.lightmodel, buf, size);
        default: return false;
    }
}

inline bool write_builtin_param(uint8_t kind, const CBParam& cp, const Matrix4& world, const CamEnv& cam,
                                uint8_t* buf, size_t size, bool world_is_identity = false,
                                DrawMatrixScratch* scratch = nullptr, const bool* precomputed_neg_det = nullptr,
                                bool* out_changed = nullptr) {
    if (kind == Builtins::None) return false;
    if (cp.offset < 0 || size_t(cp.offset) >= size) return true;
    auto note = [&](bool c) {
        if (out_changed && c) *out_changed = true;
        return true;
    };
    switch (kind) {
        case Builtins::ObjectToWorld: return note(write_fast_mat(cp, world.m, buf, size));
        case Builtins::WorldToObject: {
            if (world_is_identity) {
                return note(write_fast_mat(cp, world.m, buf, size));
            } else if (scratch) {
                if (scratch->precomputed_inv) {
                    return note(write_fast_mat(cp, scratch->precomputed_inv->m, buf, size));
                } else if (scratch->tcache && scratch->world_idx != detail::TransformWorldCache::kInvalid) {
                    scratch->precomputed_inv = &scratch->tcache->world_inv_at(scratch->world_idx);
                    return note(write_fast_mat(cp, scratch->precomputed_inv->m, buf, size));
                } else {
                    if (!scratch->has_inv) {
                        scratch->world_inv = world.inverse_affine();
                        scratch->has_inv = true;
                    }
                    return note(write_fast_mat(cp, scratch->world_inv.m, buf, size));
                }
            } else {
                const Matrix4 inv = world.inverse_affine();
                return note(write_fast_mat(cp, inv.m, buf, size));
            }
        }
        case Builtins::MatrixVP: return note(write_fast_mat(cp, cam.vp.m, buf, size));
        case Builtins::MatrixV: return note(write_fast_mat(cp, cam.view.m, buf, size));
        case Builtins::MatrixInvV: return note(write_fast_mat(cp, cam.view_inverse().m, buf, size));
        case Builtins::MatrixP: return note(write_fast_mat(cp, cam.proj_gpu.m, buf, size));
        case Builtins::MatrixMVP: {
            if (world_is_identity) {
                return note(write_fast_mat(cp, cam.vp.m, buf, size));
            } else if (scratch) {
                if (!scratch->has_mvp) {
                    scratch->mvp = cam.vp.mul_affine(world);
                    scratch->has_mvp = true;
                }
                return note(write_fast_mat(cp, scratch->mvp.m, buf, size));
            } else {
                const Matrix4 mvp = cam.vp.mul_affine(world);
                return note(write_fast_mat(cp, mvp.m, buf, size));
            }
        }
        case Builtins::MatrixMV: {
            if (world_is_identity) {
                return note(write_fast_mat(cp, cam.view.m, buf, size));
            } else if (scratch) {
                if (!scratch->has_mv) {
                    scratch->mv = cam.view.mul_affine(world);
                    scratch->has_mv = true;
                }
                return note(write_fast_mat(cp, scratch->mv.m, buf, size));
            } else {
                const Matrix4 mv = cam.view.mul_affine(world);
                return note(write_fast_mat(cp, mv.m, buf, size));
            }
        }
        case Builtins::CameraProjection: return note(write_fast_mat(cp, cam.proj_gl.m, buf, size));
        case Builtins::CameraInvProjection: return note(write_fast_mat(cp, cam.proj_gl_inverse().m, buf, size));
        case Builtins::WorldTransformParams: {
            const bool neg = world_is_identity ? false
                             : (precomputed_neg_det ? *precomputed_neg_det : world_has_neg_det(world, false, scratch));
            const float v[4] = {0.0f, 0.0f, 0.0f, neg ? -1.0f : 1.0f};
            return note(write_fast_vec(cp, v, buf, size));
        }
        case Builtins::Time: {
            const float t = shader_time();
            const float v[4] = {t / 20.0f, t, t * 2.0f, t * 3.0f};
            return note(write_fast_vec(cp, v, buf, size));
        }
        case Builtins::SinTime: return note(write_fast_vec(cp, eval_sin_time(shader_time()), buf, size));
        case Builtins::CosTime: return note(write_fast_vec(cp, eval_cos_time(shader_time()), buf, size));
        case Builtins::DeltaTime: {
            const float dt = player::state.delta_time;
            const float inv = dt > 0.0f ? 1.0f / dt : 0.0f;
            const float v[4] = {dt, inv, dt, inv};
            return note(write_fast_vec(cp, v, buf, size));
        }
        case Builtins::ProjectionParams: {
            const float n = cam.camera ? cam.camera->near_clip : 0.3f;
            const float f = cam.camera ? cam.camera->far_clip : 1000.0f;
            const float v[4] = {cam.into_texture ? -1.0f : 1.0f, n, f, 1.0f / f};
            return note(write_fast_vec(cp, v, buf, size));
        }
        case Builtins::ScreenParams: {
            const float w = float(cam.target_w), h = float(cam.target_h);
            const float v[4] = {w, h, 1.0f + 1.0f / w, 1.0f + 1.0f / h};
            return note(write_fast_vec(cp, v, buf, size));
        }
        case Builtins::ZBufferParams: {
            const float n = cam.camera ? cam.camera->near_clip : 0.3f;
            const float f = cam.camera ? cam.camera->far_clip : 1000.0f;
            const float x = -1.0f + f / n;
            const float v[4] = {x, 1.0f, x / f, 1.0f / f};
            return note(write_fast_vec(cp, v, buf, size));
        }
        case Builtins::OrthoParams: {
            const float s = cam.camera ? cam.camera->orthographic_size : 1.0f;
            const float aspect = cam.target_h ? float(cam.target_w) / float(cam.target_h) : 1.0f;
            const float v[4] = {s * aspect, s, 0.0f, cam.camera && cam.camera->orthographic ? 1.0f : 0.0f};
            return note(write_fast_vec(cp, v, buf, size));
        }
        case Builtins::CameraPos: {
            const Vector3& p = cam.camera_pos;
            const float v[4] = {p.x, p.y, p.z, 1.0f};
            return note(write_fast_vec(cp, v, buf, size));
        }
        case Builtins::ColorSpaceDouble: {
            const float v[4] = {2.0f, 2.0f, 2.0f, 2.0f};
            return note(write_fast_vec(cp, v, buf, size));
        }
        case Builtins::ProbesOcclusion: {
            const float v[4] = {1.0f, 1.0f, 1.0f, 1.0f};
            return note(write_fast_vec(cp, v, buf, size));
        }
        case Builtins::AmbientSky:
        case Builtins::AmbientEquator:
        case Builtins::AmbientGround:
        case Builtins::LightModelAmbient:
            return note(write_ambient_builtin(kind, cp, frame_ambient(), buf, size));
        default: return false;
    }
}

// Writes a light uniform from a lit pass's light block.
bool write_light_param(uint8_t kind, const CBParam& cp, const LightBlock& b, uint8_t* buf, size_t size) {
    if (cp.offset < 0 || size_t(cp.offset) >= size) return false;
    switch (kind) {
        case LightIds::LightPos0: return write_fast_vec(cp, b.light_pos, buf, size);
        case LightIds::LightColor0: return write_fast_vec(cp, b.light_color, buf, size);
#ifndef __vita__
        case LightIds::LightPositionRange: {
            // Cube shadow receivers subtract the light origin before selecting a face and comparing depth.
            const float v[] = {b.light_pos[0], b.light_pos[1], b.light_pos[2], b.inverse_range};
            return write_fast_vec(cp, v, buf, size);
        }
        case LightIds::WorldToShadow: return write_fast_mat(cp, b.world_to_shadow.m, buf, size);
        case LightIds::LightProjection: return write_fast_vec(cp, b.light_projection, buf, size);
        case LightIds::ShadowData: return write_fast_vec(cp, b.shadow_data, buf, size);
#endif
        case LightIds::WorldToLight:
#ifndef __vita__
            if (b.tex_b0 && !b.point_cookie) return write_fast_mat(cp, b.spot_projection.m, buf, size);
#endif
            return write_fast_mat(cp, b.world_to_light, buf, size);
        case LightIds::OcclusionMaskSelector: return write_fast_vec(cp, b.occlusion_mask_selector, buf, size);
        case LightIds::PosX: return write_fast_vec(cp, b.pos_x, buf, size);
        case LightIds::PosY: return write_fast_vec(cp, b.pos_y, buf, size);
        case LightIds::PosZ: return write_fast_vec(cp, b.pos_z, buf, size);
        case LightIds::Atten4: return write_fast_vec(cp, b.atten4, buf, size);
        case LightIds::VertexColors: {
            const size_t n = std::min<size_t>(8, size_t(std::max(1, cp.array_size)));
            const size_t room = size - size_t(cp.offset);
            if (!cp.matrix && cp.columns == 1 && cp.rows == 4 && room >= n * 16u) {
                return write_bytes_diff(buf + cp.offset, &b.vertex_colors[0][0], n * 16u);
            }
            pack_param(cp, &b.vertex_colors[0][0], n, buf + cp.offset, room);
            return true;
        }
        case LightIds::SHAr: case LightIds::SHAg: case LightIds::SHAb: case LightIds::SHBr: case LightIds::SHBg:
        case LightIds::SHBb: case LightIds::SHC:
            return write_fast_vec(cp, b.sh[kind - LightIds::SHAr], buf, size);
        default: return false;
    }
}

inline void write_prop_value_fast(const CBParam& cp, const PropValue& pv, uint8_t* buf, size_t size) {
    if (cp.offset < 0 || size_t(cp.offset) >= size) return;
    if (pv.type() == PropValue::Type::Texture) return;
    if (pv.type() == PropValue::Type::Array) {
        const size_t per = cp.matrix ? 16 : 4;
        const size_t max_elems = size_t(std::max(1, cp.array_size));
        const size_t n = std::min(pv.array_size() / per, max_elems);
        uint8_t* dst = buf + cp.offset;
        const size_t room = size - size_t(cp.offset);
        pack_param(cp, pv.array_data(), n, dst, room);
        if (n < max_elems) {
            int regs = 1, width = 1;
            param_shape(cp, regs, width);
            const uint32_t zero = 0;
            for (size_t e = n; e < max_elems; ++e) {
                for (int k = 0; k < regs; ++k) {
                    for (int j = 0; j < width; ++j) {
                        const size_t at = ((e * size_t(regs) + size_t(k)) * 4 + size_t(j)) * 4;
                        if (at + 4 > room) return;
                        std::memcpy(dst + at, &zero, 4);
                    }
                }
            }
        }
        return;
    }
    if (cp.matrix || pv.type() == PropValue::Type::Matrix) {
        float m[16];
        pv.copy_matrix(m);
        write_fast_mat(cp, m, buf, size);
        return;
    }
    if (pv.type() == PropValue::Type::Int && (cp.type == 1 || cp.type == 2 || cp.type == 5)) {
        const int32_t iv = pv.as_int();
        const int n = std::clamp(cp.rows, 1, 4);
        uint8_t* dst = buf + cp.offset;
        const size_t room = size - size_t(cp.offset);
        for (int i = 0; i < n && size_t(i + 1) * 4 <= room; ++i) std::memcpy(dst + size_t(i) * 4, &iv, 4);
        return;
    }
    float v[4];
    pv.copy_vec4(v);
    write_fast_vec(cp, v, buf, size);
}

Texture* texture_of(int32_t id, const Props& p) {
    const PropValue* v = lookup(id, p);
    Texture* t = v ? v->texture() : nullptr;
    return (t && !t->is_destroyed()) ? t : nullptr;
}

void write_param(const CBParam& cp, const DrawEnv& e, const Props& p, uint8_t* buf, size_t size) {
    if (cp.offset < 0 || size_t(cp.offset) >= size) return;
    if (cp.light_kind && g_lit_block) {
        write_light_param(cp.light_kind, cp, *g_lit_block, buf, size);
        return;
    }
    if (cp.builtin_kind != Builtins::None) {
        write_builtin_param(cp.builtin_kind, cp, e.world, *e.cam, buf, size, false, nullptr, &e.neg_det);
        return;
    }
    if (const PropValue* pv = lookup(cp.prop, p)) {
        write_prop_value_fast(cp, *pv, buf, size);
        return;
    }
    const uint8_t dk = cp.derived_kind;
    if (dk != Derived::None) {
        const PropValue* base = lookup(cp.derived_base, p);
        float v[4] = {};
        if (dk == Derived::ST) {
            if (base) base->copy_st(v);
            else v[0] = v[1] = 1.0f;
        } else if (dk == Derived::TexelSize) {
            Texture* bt = base ? base->texture() : nullptr;
            Texture* t = (bt && !bt->is_destroyed()) ? bt : nullptr;
            int iw = 4, ih = 4;
            if (t) t->sampled_size(iw, ih);
            const float w = float(iw), h = float(ih);
            v[0] = 1.0f / w;
            v[1] = 1.0f / h;
            v[2] = w;
            v[3] = h;
        } else {
            v[0] = v[1] = 1.0f;
        }
        write_fast_vec(cp, v, buf, size);
    }
}

float state_float(const StateValue& sv, const Props& p) {
    if (sv.prop >= 0)
        if (const PropValue* v = lookup(sv.prop, p)) return v->as_float();
    return sv.value;
}

const StencilOverride* g_stencil_override = nullptr;
uint8_t g_reserved_stencil_bits = 0;

gfx::PipelineState resolve_state(const PassState& s, const Props& p, bool front_ccw) {
    gfx::PipelineState st;
    auto u8 = [&](const StateValue& sv) -> uint8_t {
        const float f = state_float(sv, p);
        return uint8_t(int(f + (f >= 0.0f ? 0.5f : -0.5f)));
    };
    st.blend.src = u8(s.src);
    st.blend.dst = u8(s.dst);
    st.blend.src_alpha = u8(s.src_alpha);
    st.blend.dst_alpha = u8(s.dst_alpha);
    st.blend.op = u8(s.op);
    st.blend.op_alpha = u8(s.op_alpha);
    st.blend.write_mask = u8(s.col_mask);
    uint8_t zt = u8(s.ztest);
    // Reversed Z: the comparisons turn around.
    switch (zt) {
        case 2: zt = 5; break;
        case 4: zt = 7; break;
        case 5: zt = 2; break;
        case 7: zt = 4; break;
    }
    st.ztest = zt;
    st.zwrite = u8(s.zwrite) != 0;
    st.cull = u8(s.cull);
    st.depth_clip = u8(s.zclip) != 0;
    st.offset_factor = state_float(s.offset_factor, p);
    st.offset_units = state_float(s.offset_units, p);
    st.front_ccw = front_ccw;
    if (s.has_stencil) {
        auto resolve_face = [&](const StencilOpState& face, const StencilOpState& base) -> gfx::StencilFace {
            gfx::StencilFace f;
            uint8_t comp = u8(stencil_face_value(face.comp, base.comp, 8.0f));
            f.comp = comp == 0 ? 8 : comp;  // 0 = Disabled -> Always
            f.pass = u8(stencil_face_value(face.pass, base.pass, 0.0f));
            f.fail = u8(stencil_face_value(face.fail, base.fail, 0.0f));
            f.zfail = u8(stencil_face_value(face.zfail, base.zfail, 0.0f));
            return f;
        };
        st.stencil.ref = u8(s.stencil_ref);
        st.stencil.read_mask = u8(s.stencil_read_mask);
        st.stencil.write_mask = u8(s.stencil_write_mask);
        st.stencil.front = resolve_face(s.stencil_op_front, s.stencil_op);
        st.stencil.back = resolve_face(s.stencil_op_back, s.stencil_op);
        auto face_active = [](const gfx::StencilFace& f) {
            return f.comp != 8 || f.pass != 0 || f.fail != 0 || f.zfail != 0;
        };
        st.stencil.enabled = face_active(st.stencil.front) || face_active(st.stencil.back);
    }
    return st;
}

inline gfx::Sampler decode_inline_sampler(uint32_t flags) {
    gfx::Sampler s;
    const uint32_t filt = flags & 3;
    s.filter = filt == 0 ? gfx::Filter::Point : filt == 1 ? gfx::Filter::Bilinear : gfx::Filter::Trilinear;
    s.wrap_u = gfx::Wrap((flags >> 2) & 3);
    s.wrap_v = gfx::Wrap((flags >> 4) & 3);
    s.wrap_w = gfx::Wrap((flags >> 6) & 3);
    return s;
}

template <class Pred>
bool pass_state_any_value(const PassState& s, Pred&& pred) {
    if (pred(s.src) || pred(s.dst) || pred(s.src_alpha) || pred(s.dst_alpha) || pred(s.op) || pred(s.op_alpha) ||
        pred(s.col_mask) || pred(s.ztest) || pred(s.zwrite) || pred(s.cull) || pred(s.zclip) ||
        pred(s.offset_factor) || pred(s.offset_units))
        return true;
    if (s.has_stencil) {
        if (pred(s.stencil_ref) || pred(s.stencil_read_mask) || pred(s.stencil_write_mask)) return true;
        auto chk_face = [&](const StencilOpState& face, const StencilOpState& base) {
            return pred(stencil_face_value(face.comp, base.comp, 8.0f)) ||
                   pred(stencil_face_value(face.pass, base.pass, 0.0f)) ||
                   pred(stencil_face_value(face.fail, base.fail, 0.0f)) ||
                   pred(stencil_face_value(face.zfail, base.zfail, 0.0f));
        };
        if (chk_face(s.stencil_op_front, s.stencil_op) || chk_face(s.stencil_op_back, s.stencil_op)) return true;
    }
    return false;
}

template <class F>
void for_each_pass_state_value(const PassState& s, F&& fn) {
    pass_state_any_value(s, [&](const StateValue& sv) {
        fn(sv);
        return false;
    });
}

gfx::Texture* default_for(const ShaderData* sd, int32_t prop) {
    if (sd)
        if (const ShaderProperty* p = sd->property(prop)) return default_texture(p->default_texture);
    static const int32_t kShadowMask = property_id("unity_ShadowMask");
    static const int32_t kProbeVol = property_id("unity_ProbeVolumeSH");
    if (prop == kShadowMask || prop == kProbeVol) return default_texture("white");
    return default_texture("gray");
}

inline uint64_t next_cb_version() {
    static uint64_t g_cb_ver = 1;
    return g_cb_ver++;
}

}  // namespace

namespace detail {

std::vector<const PreparedPass*> g_pending_passes;

}  // namespace detail

namespace {

bool same_state(const gfx::PipelineState& a, const gfx::PipelineState& b) {
    const gfx::BlendState &x = a.blend, &y = b.blend;
    const gfx::StencilState &sx = a.stencil, &sy = b.stencil;
    auto same_face = [](const gfx::StencilFace& u, const gfx::StencilFace& v) {
        return u.comp == v.comp && u.pass == v.pass && u.fail == v.fail && u.zfail == v.zfail;
    };
    return x.src == y.src && x.dst == y.dst && x.src_alpha == y.src_alpha && x.dst_alpha == y.dst_alpha && x.op == y.op &&
           x.op_alpha == y.op_alpha && x.write_mask == y.write_mask && a.ztest == b.ztest && a.zwrite == b.zwrite &&
           a.cull == b.cull && a.front_ccw == b.front_ccw && a.depth_clip == b.depth_clip &&
           std::memcmp(&a.offset_factor, &b.offset_factor, 4) == 0 && std::memcmp(&a.offset_units, &b.offset_units, 4) == 0 &&
           a.scissor == b.scissor && sx.enabled == sy.enabled &&
           (!sx.enabled || (sx.ref == sy.ref && sx.read_mask == sy.read_mask && sx.write_mask == sy.write_mask &&
                            same_face(sx.front, sy.front) && same_face(sx.back, sy.back)));
}

}  // namespace

namespace detail {

// True when both send exactly the same to the device.
bool same_pass(const PreparedPass& a, const PreparedPass& b) {
    if (a.vs != b.vs || a.ps != b.ps || !same_state(a.state, b.state) || a.data != b.data ||
        a.constants.size() != b.constants.size() || a.textures.size() != b.textures.size() ||
        a.samplers.size() != b.samplers.size())
        return false;
    for (size_t i = 0; i < a.constants.size(); i++) {
        const auto &x = a.constants[i], &y = b.constants[i];
        if (x.stage != y.stage || x.slot != y.slot || x.offset != y.offset || x.size != y.size) return false;
    }
    for (size_t i = 0; i < a.textures.size(); i++) {
        const auto &x = a.textures[i], &y = b.textures[i];
        if (x.stage != y.stage || x.slot != y.slot || x.texture != y.texture || x.sampler_slot != y.sampler_slot ||
            (x.sampler_slot >= 0 && !(x.sampler == y.sampler)))
            return false;
    }
    for (size_t i = 0; i < a.samplers.size(); i++) {
        const auto &x = a.samplers[i], &y = b.samplers[i];
        if (x.stage != y.stage || x.slot != y.slot || !(x.sampler == y.sampler)) return false;
    }
    return true;
}

}  // namespace detail

namespace {

void prepare_stage(gfx::Stage stage, const ProgramVariant& v, const DrawEnv& e, const Props& p, PreparedPass& out) {
    ensure_param_meta(v);
    for (const CBLayout& cb : v.cbs) {
        if (cb.slot < 0 || cb.size <= 0) continue;
        size_t off = out.data.size();
        out.data.resize(off + size_t(cb.size), 0);
        for (const CBParam& cp : cb.params) write_param(cp, e, p, out.data.data() + off, size_t(cb.size));
        out.constants.push_back({stage, cb.slot, off, size_t(cb.size), next_cb_version()});
    }
    const gfx::Program* stage_prog = stage == gfx::Stage::Vertex ? out.programs.vs : out.programs.ps;
    for (const TexBinding& tb : v.textures) {
        if (stage_prog && !stage_prog->reads_texture_slot(tb.slot)) continue;
        gfx::Texture* lt = nullptr;
        gfx::Sampler ls;
        if (g_lit_block && light_texture(tb.prop, *g_lit_block, stage_prog, tb.slot, lt, ls)) {
            out.textures.push_back({stage, tb.slot, lt ? lt : default_for(p.shader, tb.prop), tb.sampler_slot, ls});
            continue;
        }
        if (const Substitute* sub = p.substitution(tb.prop)) {
            gfx::Texture* g = sub->gpu ? sub->gpu : default_for(p.shader, tb.prop);
            out.textures.push_back({stage, tb.slot, g, tb.sampler_slot, sub->sampler});
            continue;
        }
        Texture* t = texture_of(tb.prop, p);
        gfx::Texture* g = t ? t->gpu() : nullptr;
        if (!g) g = default_for(p.shader, tb.prop);
        out.textures.push_back({stage, tb.slot, g, tb.sampler_slot, t ? t->sampler() : gfx::Sampler()});
    }
    for (const InlineSampler& is : v.samplers) {
        out.samplers.push_back({stage, is.slot, decode_inline_sampler(is.flags)});
    }
}

}  // namespace

namespace detail {

// What draw_pass would send for this pass; false if the pass draws nothing.
bool prepare_pass(const ShaderData& sd, const ShaderPass& pass, const Props& props, const std::vector<std::string>& keywords,
                  const DrawEnv& env, PreparedPass& out) {
    out.clear();
    if (pass.type != 0) return false;
    ScopedPendingPass pin_out(&out);
    const ProgramVariant* vs = select_variant(sd, pass.vs, keywords);
    const ProgramVariant* ps = select_variant(sd, pass.ps, keywords);
    if (!vs || !ps) return false;
    out.programs = pair_programs(*vs, *ps);
    if (!out.programs.vs || !out.programs.ps) return false;
    out.vs = vs;
    out.ps = ps;
    prepare_stage(gfx::Stage::Vertex, *vs, env, props, out);
    prepare_stage(gfx::Stage::Fragment, *ps, env, props, out);
    out.state = resolve_state(pass.state, props, env.into_texture ^ env.neg_det);
    apply_engine_stencil(out.state, g_stencil_override, g_reserved_stencil_bits);
    return true;
}

// Sends a prepared pass and draws geometry with it.
void submit_pass(const PreparedPass& pp, gfx::DrawCall geometry) {
    submit_pass_ranges(pp, geometry, nullptr, 0);
}

void submit_pass_ranges(const PreparedPass& pp, gfx::DrawCall geometry, const gfx::DrawIndexRange* ranges,
                        size_t range_count) {
    gfx::Device* dev = device();
    if (!dev) return;
    for (gfx::Stage stage : {gfx::Stage::Vertex, gfx::Stage::Fragment}) {
        for (const auto& c : pp.constants)
            if (c.stage == stage) dev->set_constants_versioned(stage, c.slot, pp.data.data() + c.offset, c.size, c.version);
        for (const auto& t : pp.textures)
            if (t.stage == stage) {
                dev->set_texture(stage, t.slot, t.texture);
                if (t.sampler_slot >= 0) dev->set_sampler(stage, t.sampler_slot, t.sampler);
            }
        for (const auto& s : pp.samplers)
            if (s.stage == stage) dev->set_sampler(stage, s.slot, s.sampler);
    }
    if (!geometry.resolve_vertices(pp.programs.vs)) return;
    geometry.vs = pp.programs.vs;
    geometry.ps = pp.programs.ps;
    geometry.state = pp.state;
    if (ranges && range_count > 0) {
        dev->draw_indexed_ranges(geometry, ranges, range_count);
    } else {
        dev->draw(geometry);
    }
}

}  // namespace detail

namespace {

// GrabPass: copies the target as drawn so far into a texture and sets it as the global the shader's later passes
// sample (`pass.grab_name`, else _GrabTexture). Unnamed grabs copy for every object; a named one copies once per frame
// and target, for the first object that uses it, as Unity does. Where the device can't copy mid-frame (sceGxm) the
// texture stays as it was.
void grab(const ShaderPass& pass) {
    flush_opaque_forward_add_fast();
    sync_deferred_blit_for_draw();
    gfx::Device* dev = device();
    if (!dev || !dev->grabs()) return;
    struct Grab {
        RenderTexture* rt = nullptr;  // the run's, never destroyed
        int frame = -1;
        const RenderTexture* target = nullptr;
    };
    static std::unordered_map<int32_t, Grab> grabs;
    static const int32_t unnamed = property_id("_GrabTexture");
    const bool named = !pass.grab_name.empty();
    const int32_t id = named ? property_id(pass.grab_name) : unnamed;
    Grab& g = grabs[id];
    if (named && g.rt && g.frame == g_frame && g.target == g_target_rt) {
        global_properties().set_texture(id, g.rt);
        return;
    }
    gfx::Texture* src = nullptr;
    int w = 0, h = 0;
    int32_t format = 8;  // R8G8B8A8_UNorm, the back buffer's
    if (g_target_rt) {
        src = g_target_rt->color.get();
        if (!src) return;  // a depth-only target
        w = src->desc.width;
        h = src->desc.height;
        format = g_target_rt->color_format;
    } else {
        dev->backbuffer_size(w, h);
    }
    if (w <= 0 || h <= 0) return;
    if (!g.rt) {
        g.rt = new RenderTexture();
        g.rt->name = named ? pass.grab_name : "_GrabTexture";
        g.rt->managed_class = render_classes().render_texture;
        g.rt->hide_flags = 61;  // HideAndDontSave, as the engine's other internal objects
    }
    g.rt->width = w;
    g.rt->height = h;
    bump_render_texture_state_generation();
    g.rt->color_format = format;
    g.rt->depth_format = 0;
    g.rt->srgb = fmt::is_srgb(format);
    if (!g.rt->create() || !g.rt->color) return;
    if (src) dev->copy_texture(src, g.rt->color.get());
    else if (!dev->copy_backbuffer(g.rt->color.get())) return;
    if (g.frame < 0)
        RLOG("render", "GrabPass: first grab into %s (%dx%d, %s)", g.rt->name.c_str(), w, h,
             g_target_rt ? g_target_rt->name.c_str() : "the back buffer");
    g.frame = g_frame;
    g.target = g_target_rt;
    global_properties().set_texture(id, g.rt);
}

void bind_stage_direct(gfx::Device* dev, gfx::Stage stage, const ProgramVariant& v, const gfx::Program* program,
                       const DrawEnv& e, const Props& p) {
    ensure_param_meta(v);
    alignas(16) uint8_t stack_cb[4096];
    static std::vector<uint8_t> heap_cb;
    for (const CBLayout& cb : v.cbs) {
        if (cb.slot < 0 || cb.size <= 0) continue;
        const size_t sz = size_t(cb.size);
        uint8_t* dst = stack_cb;
        if (sz <= sizeof(stack_cb)) {
            std::memset(dst, 0, sz);
        } else {
            heap_cb.assign(sz, 0);
            dst = heap_cb.data();
        }
        for (const CBParam& cp : cb.params) write_param(cp, e, p, dst, sz);
        dev->set_constants(stage, cb.slot, dst, sz);
    }
    for (const TexBinding& tb : v.textures) {
        if (program && !program->reads_texture_slot(tb.slot)) continue;
        gfx::Texture* lt = nullptr;
        gfx::Sampler ls;
        if (g_lit_block && light_texture(tb.prop, *g_lit_block, program, tb.slot, lt, ls)) {
            dev->set_texture(stage, tb.slot, lt ? lt : default_for(p.shader, tb.prop));
            if (tb.sampler_slot >= 0) dev->set_sampler(stage, tb.sampler_slot, ls);
            continue;
        }
        if (const Substitute* sub = p.substitution(tb.prop)) {
            gfx::Texture* g = sub->gpu ? sub->gpu : default_for(p.shader, tb.prop);
            dev->set_texture(stage, tb.slot, g);
            if (tb.sampler_slot >= 0) dev->set_sampler(stage, tb.sampler_slot, sub->sampler);
            continue;
        }
        Texture* t = texture_of(tb.prop, p);
        gfx::Texture* g = t ? t->gpu() : nullptr;
        if (!g) g = default_for(p.shader, tb.prop);
        dev->set_texture(stage, tb.slot, g);
        if (tb.sampler_slot >= 0) dev->set_sampler(stage, tb.sampler_slot, t ? t->sampler() : gfx::Sampler());
    }
    for (const InlineSampler& is : v.samplers) {
        dev->set_sampler(stage, is.slot, decode_inline_sampler(is.flags));
    }
}

bool draw_pass_resolved(gfx::Device* dev, const ShaderPass& pass, const ProgramVariant& vs, const ProgramVariant& ps,
                        const PairPrograms& programs, const Props& props, const DrawEnv& env, gfx::DrawCall geometry) {
    if (!geometry.resolve_vertices(programs.vs)) return false;
    bind_stage_direct(dev, gfx::Stage::Vertex, vs, programs.vs, env, props);
    bind_stage_direct(dev, gfx::Stage::Fragment, ps, programs.ps, env, props);
    geometry.vs = programs.vs;
    geometry.ps = programs.ps;
    geometry.state = resolve_state(pass.state, props, env.into_texture ^ env.neg_det);
    if (g_light_scissor_active) geometry.state.scissor = true;
    apply_engine_stencil(geometry.state, g_stencil_override, g_reserved_stencil_bits);
    return dev->draw_checked(geometry);
}

}  // namespace

namespace detail {

// Draws geometry with one pass. `geometry` has the vertex/index part of the call filled.
bool draw_pass(const ShaderData& sd, const ShaderPass& pass, const Props& props, const std::vector<std::string>& keywords,
               const DrawEnv& env, gfx::DrawCall geometry) {
    sync_deferred_blit_for_draw();
    if (pass.type == 2) {
        grab(pass);
        return false;  // GrabPass captures the target; it does not emit a geometry/stencil draw
    }
    gfx::Device* dev = device();
    if (!dev || pass.type != 0) return false;
    const ProgramVariant* vs = select_variant(sd, pass.vs, keywords);
    const ProgramVariant* ps = select_variant(sd, pass.ps, keywords);
    if (!vs || !ps) return false;
    PairPrograms programs = pair_programs(*vs, *ps, g_lit_spot_cookie);
    if (!programs.vs || !programs.ps) return false;
    return draw_pass_resolved(dev, pass, *vs, *ps, programs, props, env, geometry);
}

}  // namespace detail

namespace {

// Sprite meshes have no normals: Unity's SpriteRenderer gives a lit shader the normal (0, 0, -1) and the tangent
// (1, 0, 0, -1). A lit draw without them reads those from a constant stream (stride 0) rather than the device's zeros,
// which a lit shader would normalize into NaN. `attribs` has room for 18.
// Construct the extra draw and its attributes only when a shader needs a missing channel.
struct NormalFallback {
    explicit NormalFallback(const gfx::DrawCall& in) : call(in) {}
    gfx::DrawCall call;
    gfx::VertexAttrib attribs[18];
};

// Sprite meshes have no normals: Unity's SpriteRenderer gives a lit shader the normal (0, 0, -1) and the tangent
// (1, 0, 0, -1). A lit draw without them reads those from a constant stream (stride 0) rather than the device's zeros,
// which a lit shader would normalize into NaN. `attribs` has room for 18.
// `need_mask`: bit 0 = Normal needed, bit 1 = Tangent needed (default 3 = both).
const gfx::DrawCall& with_default_normals(const gfx::DrawCall& in, std::optional<NormalFallback>& fallback,
                                          uint8_t need_mask = 3u) {
    constexpr uint8_t kHaveBoth = gfx::DrawCall::kSemanticMaskValid | gfx::DrawCall::kSemanticNormal |
                                  gfx::DrawCall::kSemanticTangent;
    if ((in.present_semantics & kHaveBoth) == kHaveBoth || need_mask == 0u) return in;
    bool has_n = false, has_t = false;
    if (in.present_semantics & gfx::DrawCall::kSemanticMaskValid) {
        has_n = (in.present_semantics & gfx::DrawCall::kSemanticNormal) != 0;
        has_t = (in.present_semantics & gfx::DrawCall::kSemanticTangent) != 0;
    } else {
        for (int i = 0; i < in.attrib_count; i++) {
            has_n = has_n || in.attribs[i].semantic == gfx::Semantic::Normal;
            has_t = has_t || in.attribs[i].semantic == gfx::Semantic::Tangent;
        }
    }
    const bool add_n = (need_mask & 1u) != 0 && !has_n;
    const bool add_t = (need_mask & 2u) != 0 && !has_t;
    if ((!add_n && !add_t) || in.stream_count >= 16 || in.stream_count < 0 || in.attrib_count > 16) return in;
    gfx::Device* dev = device();
    static gfx::Device* buf_dev = nullptr;
    static std::unique_ptr<gfx::Buffer>& buf = *new std::unique_ptr<gfx::Buffer>();  // never destroyed (exit order)
    if (buf_dev != dev || !buf) {
        const float data[8] = {0, 0, -1, 0, 1, 0, 0, -1};
        buf = dev ? dev->create_buffer(gfx::BufferKind::Vertex, sizeof data, data, gfx::BufferUsage::Static) : nullptr;
        buf_dev = dev;
    }
    if (!buf) return in;
    auto& [out, attribs] = fallback.emplace(in);
    int n = 0;
    for (; n < in.attrib_count; n++) attribs[n] = in.attribs[n];
    const uint8_t s = uint8_t(in.stream_count);
    if (add_n) attribs[n++] = {gfx::Semantic::Normal, 0, gfx::AttribFormat::Float32, 3, s, 0};
    if (add_t) attribs[n++] = {gfx::Semantic::Tangent, 0, gfx::AttribFormat::Float32, 4, s, 16};
    out.attribs = attribs;
    out.attrib_count = n;
    out.streams[s] = {buf.get(), 0, 0};
    out.stream_count = in.stream_count + 1;
    out.present_semantics = gfx::DrawCall::kSemanticMaskValid |
                            ((has_n || add_n) ? gfx::DrawCall::kSemanticNormal : 0u) |
                            ((has_t || add_t) ? gfx::DrawCall::kSemanticTangent : 0u);
    return out;
}

uint16_t compute_vs_channel_mask(const gfx::Program* vs) {
    if (!vs || vs->inputs.empty()) return 0xffffu;
    uint16_t mask = 0u;
    for (const gfx::ProgramInput& in : vs->inputs) {
        switch (in.semantic) {
            case gfx::Semantic::Position: mask |= uint16_t(1u << 0); break;
            case gfx::Semantic::Normal: mask |= uint16_t(1u << 1); break;
            case gfx::Semantic::Tangent: mask |= uint16_t(1u << 2); break;
            case gfx::Semantic::Color: mask |= uint16_t(1u << 3); break;
            case gfx::Semantic::TexCoord:
                if (in.index < 8) mask |= uint16_t(1u << (4 + in.index));
                else return 0xffffu;
                break;
            case gfx::Semantic::BlendWeight: mask |= uint16_t(1u << 12); break;
            case gfx::Semantic::BlendIndices: mask |= uint16_t(1u << 13); break;
            default: return 0xffffu;
        }
    }
    return mask;
}

const ShaderPass* add_pass_of(const SubShader& sub) {
    for (const ShaderPass& p : sub.passes)
        if (p.type == 0 && light_mode_of(p) == LightMode::ForwardAdd) return &p;
    return nullptr;
}

}  // namespace

namespace detail {

// Whether a camera pass is drawn lit for this camera: a ForwardBase pass whose programs (as `keywords` select them)
// read a light input, or whose shader adds light passes, while lighting can change it (lighting_matters).
bool pass_drawn_lit(const Material* mat, const ShaderData& sd, const SubShader& sub, const ShaderPass& pass,
                    const std::vector<std::string>& keywords) {
    if (pass.type != 0 || light_mode_of(pass) != LightMode::ForwardBase) return false;
    // Classified once per (material, pass, keywords): the unlit path costs a lookup, not a variant selection.
    uint8_t reads = 0;
    if (mat) {
        if (!mat->pass_cache_) mat->pass_cache_ = std::make_unique<Material::PassCaches>();
        Material::PassCaches& pcs = *mat->pass_cache_;
        size_t kw_key = 0;
        if (&keywords != &mat->keywords)
            for (const std::string& k : keywords) kw_key = kw_key * 1099511628211ull ^ std::hash<std::string>()(k);
        const uint64_t ggen = global_keywords_generation();
        Material::LitClass* hit = nullptr;
        for (Material::LitClass& c : pcs.lit_class)
            if (c.pass == &pass && c.sd == &sd && c.mat_kw_ver == mat->keywords_version && c.ggen == ggen &&
                c.kw_key == kw_key)
                hit = &c;
        if (!hit) {
            hit = &pcs.lit_class[pcs.lit_class_next];
            pcs.lit_class_next = uint8_t((pcs.lit_class_next + 1) % 2);
            *hit = Material::LitClass{&pass, &sd, mat->keywords_version, ggen, kw_key,
                                      classify_lit_pass(sd, sub, pass, keywords)};
        }
        reads = hit->reads;
    } else {
        reads = classify_lit_pass(sd, sub, pass, keywords);
    }
    if (!reads) return false;
    return lighting_matters(uint8_t(reads & ~kHasAddPass));
}

bool variant_reads_vertex_lights(const ProgramVariant* vs) {
    if (!vs) return false;
    ensure_param_meta(*vs);
    for (const CBLayout& cb : vs->cbs)
        for (const CBParam& cp : cb.params)
            if (cp.light_kind == LightIds::PosX) return true;
    return false;
}

// Draws a ForwardBase pass as Unity's forward path does: the base pass with the object's ambient, main directional
// light and vertex lights, then the shader's ForwardAdd pass once per further per-pixel light, each with that light's
// keyword. The slow path (no compiled plan); the plans' is draw_lit.
bool draw_pass_lit(const Material* mat, const ShaderData& sd, const SubShader& sub, const ShaderPass& base,
                   const Props& props, const std::vector<std::string>& keywords, const DrawEnv& env,
                   const gfx::DrawCall& call, const std::vector<std::string>* baked_keywords,
                   const gfx::DrawIndexRange* ranges, size_t range_count) {
    auto emit_pass = [&](const ShaderPass& pass, const std::vector<std::string>& pass_kw,
                         const gfx::DrawCall& geom) -> bool {
        if (ranges && range_count > 0) {
            PreparedPass pp;
            if (!prepare_pass(sd, pass, props, pass_kw, env, pp)) return false;
            submit_pass_ranges(pp, geom, ranges, range_count);
            return true;
        }
        return draw_pass(sd, pass, props, pass_kw, env, geom);
    };
    // A baked base can be the only source of light, even with black ambient and no active lights.
    if (!baked_keywords && !pass_drawn_lit(mat, sd, sub, base, keywords)) {
        return emit_pass(base, keywords, call);
    }
    static std::vector<std::string> kw;
    OnePassLightMode op_mode = OnePassLightMode::Off;
    if (!baked_keywords && sprite_onepass_lights_enabled()) {
        kw.assign(keywords.begin(), keywords.end());
        add_base_keywords(kw, true);
        const ProgramVariant* vl_vs = select_variant(sd, base.vs, kw);
        const ProgramVariant* vl_ps = select_variant(sd, base.ps, kw);
        if (vl_vs && vl_ps && variant_reads_vertex_lights(vl_vs)) {
            op_mode = OnePassLightMode::Enabled;
        }
    }
    const ObjectLights& ol = object_lights(op_mode);
    std::optional<NormalFallback> fallback;
    const gfx::DrawCall& c = with_default_normals(call, fallback);
    if (baked_keywords) {
        kw = *baked_keywords;
        kw.emplace_back("DIRECTIONAL");
    } else {
        kw.assign(keywords.begin(), keywords.end());
        add_base_keywords(kw, ol.vertex_lights);
    }
    g_lit_block = ol.base;
    g_light_scissor_active = false;
    g_lit_spot_cookie = false;
    bool drew = emit_pass(base, kw, c);
    if (const ShaderPass* add = ol.add_count ? add_pass_of(sub) : nullptr) {
        const CamEnv& cam = env.cam ? *env.cam : current_cam_env();
        for (uint32_t i = 0; i < ol.add_count; i++) {
            if (!begin_forward_add_scissor(ol, i, cam)) continue;
            kw.assign(keywords.begin(), keywords.end());
            append_add_keywords(kw, forward_kind(ol, i, mat));
            g_lit_block = ol.add[i];
            g_lit_spot_cookie = (ol.add_kind[i] == AddKind::SpotCookie);
            drew |= emit_pass(*add, kw, c);
        }
    }
    g_lit_spot_cookie = false;
    g_light_scissor_active = false;
    g_lit_block = nullptr;
    return drew;
}

bool pass_drawn_by_camera(const ShaderPass& p) {
    const LightMode m = light_mode_of(p);
    return m == LightMode::Unlit || m == LightMode::ForwardBase;
}

}  // namespace detail

namespace {

// --- texture packs: which draws may leave the stand-in -----------------------------------------
//
// A draw whose _MainTex is a texture pack's stand-in (render/texture_pack.h) goes to a page only if
// that draws the same, pass by pass. Whether a pass samples _MainTex at the mesh's UVs can't be told
// in general from its programs or from test draws (a pass may sample elsewhere for other uniforms,
// vertex colours or matrices than a test used), so the game port, which knows its shaders, declares
// it in the manifest, by the SHA-256 of the game's own programs (texture_pack_manifest.h):
//   - Statically, from the reflection data, the pass binds the stand-in only as _MainTex, in the
//     fragment program, whose samplers are the textures' own (no inline samplers); it doesn't read
//     _MainTex_TexelSize; and if it reads _MainTex_ST, that is (1, 1, 0, 0).
//   - The port declares the pair of programs kSamplesUV0.
//   - The mapping (texture_pack::map): every texel the stand-in's sampler can reach at the drawn UVs
//     lies in one frame and its border, and the stand-in has no mips.
// A draw that can't go to a page draws without the stand-in's texels only if every pass that binds
// it is declared kZeroIndependent and the declared property is 0 where the declaration says (as a
// fill drawn with a colour multiplier of 0). Otherwise the stand-in decodes its source. Nothing here
// draws: the decision is the declarations' and the mapping's.

bool reads_param(const ProgramVariant* v, int32_t prop) {
    for (const CBLayout& cb : v->cbs)
        for (const CBParam& cp : cb.params)
            if (cp.prop == prop) return true;
    return false;
}

// Every constant of a program that reads `prop`, with the bytes the GPU gets for it in this draw:
// write_param's own output, into a buffer of the constant buffer's size, so the gate sees exactly
// what submission sends (an explicit _MainTex_ST in a MaterialPropertyBlock, the material or the
// globals wins over the texture's own scale and offset, as it does there).
template <class F> bool each_sent(const ProgramVariant* v, int32_t prop, const Props& p, F&& f) {
    ensure_param_meta(*v);
    uint8_t stack_buf[512];
    std::vector<uint8_t> heap_buf;
    for (const CBLayout& cb : v->cbs)
        for (const CBParam& cp : cb.params) {
            if (cp.prop != prop) continue;
            if (cb.size <= 0 || cp.offset < 0 || cp.offset >= cb.size) return false;
            const size_t sz = size_t(cb.size);
            uint8_t* ptr = stack_buf;
            if (sz <= sizeof stack_buf) {
                std::memset(stack_buf, 0, sz);
            } else {
                heap_buf.assign(sz, 0);
                ptr = heap_buf.data();
            }
            write_param(cp, DrawEnv(), p, ptr, sz);
            if (!f(cp, ptr + cp.offset, size_t(cb.size - cp.offset))) return false;
        }
    return true;
}

// The GPU gets (1, 1, 0, 0) for every _MainTex_ST the programs read.
bool st_is_identity(const ProgramVariant* vs, const ProgramVariant* ps, const Props& p) {
    static const int32_t st = property_id("_MainTex_ST");
    auto identity = [](const CBParam& cp, const uint8_t* b, size_t room) {
        if (cp.matrix || cp.array_size > 0 || cp.type != 0 || cp.rows != 4 || room < 16) return false;
        float v[4];
        std::memcpy(v, b, 16);
        return v[0] == 1.0f && v[1] == 1.0f && v[2] == 0.0f && v[3] == 0.0f;
    };
    return each_sent(vs, st, p, identity) && each_sent(ps, st, p, identity);
}

}  // namespace

namespace detail {

// How a pass reads the stand-in `t`, from the reflection data (see above). It reads it as _MainTex
// only if: only the fragment program binds it, as _MainTex, with a sampler register of its own that
// no other binding of the program shares, and no texture register another binding shares (the
// sampler and texture set last for a shared register would be the other binding's); the program has
// no inline samplers; neither program reads _MainTex_TexelSize; and the GPU gets the identity for
// _MainTex_ST.
PassUse pass_use(const ProgramVariant* vs, const ProgramVariant* ps, const Texture* t, const Props& p) {
    static const int32_t texel_size = property_id("_MainTex_TexelSize");
    const int32_t main = builtins().main_tex;
    PassUse use = PassUse::None;
    for (const ProgramVariant* v : {vs, ps})
        for (const TexBinding& tb : v->textures) {
            if (texture_of(tb.prop, p) != t) continue;
            if (tb.prop != main || v == vs || !v->samplers.empty() || tb.sampler_slot < 0) return PassUse::Other;
            for (const TexBinding& o : v->textures)
                if (&o != &tb && (o.slot == tb.slot || o.sampler_slot == tb.sampler_slot)) return PassUse::Other;
            use = PassUse::MainTex;
        }
    if (use == PassUse::None) return use;
    if (reads_param(vs, texel_size) || reads_param(ps, texel_size) || !st_is_identity(vs, ps, p)) return PassUse::Other;
    return use;
}

}  // namespace detail

namespace {

// The device runs Cg ports instead of the game's DXBC (GXM): a declaration names the game's
// programs, and must name the Cg programs that run for them too (render/program_source.h).
#ifdef __vita__
constexpr bool kDeviceRunsCg = true;
#else
constexpr bool kDeviceRunsCg = false;
#endif

}  // namespace

namespace detail {

// The declaration for the programs this device runs for a pass: by the game's programs' SHA-256,
// and on a device that runs Cg ports, by their Cg digests too.
const texture_pack::ManifestPass* declaration_for(const ProgramVariant* vs, const ProgramVariant* ps) {
    static uint64_t cached_gen = UINT64_MAX;
    static std::map<std::pair<const ProgramVariant*, const ProgramVariant*>, const texture_pack::ManifestPass*> cache;
    const uint64_t gen = texture_pack::generation();
    if (cached_gen != gen) {
        cache.clear();
        cached_gen = gen;
    }
    const auto key = std::make_pair(vs, ps);
    auto it = cache.find(key);
    if (it != cache.end()) return it->second;
    const texture_pack::ManifestPass* decl = texture_pack::declared_pass(vs->sha256, ps->sha256);
    if (!decl || !kDeviceRunsCg) return cache.emplace(key, decl).first->second;
    const PairPrograms pair = pair_programs(*vs, *ps);
    if (pair.vs_cg && pair.ps_cg && std::memcmp(decl->gxm_vs_sha256, pair.vs_cg, 32) == 0 &&
        std::memcmp(decl->gxm_ps_sha256, pair.ps_cg, 32) == 0)
        return cache.emplace(key, decl).first->second;
    char key_buf[48];
    std::snprintf(key_buf, sizeof key_buf, "%p:%p", static_cast<const void*>(vs), static_cast<const void*>(ps));
    RWARN_ONCE_KEY("texture-pack", key_buf,
                   "a pass declared by its programs' SHA-256 runs Cg programs %s / %s here, not the ones declared "
                   "(%s / %s): its draws decode their source",
                   pair.vs_cg ? hex(pair.vs_cg, 8).c_str() : "(no port)",
                   pair.ps_cg ? hex(pair.ps_cg, 8).c_str() : "(no port)", hex(decl->gxm_vs_sha256, 8).c_str(),
                   hex(decl->gxm_ps_sha256, 8).c_str());
    return cache.emplace(key, nullptr).first->second;
}

bool drawable(const ShaderPass& pass, const ShaderData& sd, const std::vector<std::string>& kw, const ProgramVariant*& vs,
              const ProgramVariant*& ps, PairPrograms* programs, bool spot_cookie) {
    if (pass.type != 0) return false;
    vs = select_variant(sd, pass.vs, kw);
    ps = select_variant(sd, pass.ps, kw);
    if (!vs || !ps) return false;
    const PairPrograms pair = pair_programs(*vs, *ps, spot_cookie);
    if (programs) *programs = pair;
    return pair.vs && pair.ps;
}

// Whether a kZeroIndependent declaration holds for this draw: a program of the pass reads the
// declared property, and every constant that reads it gets 0 in every component of the mask, as
// write_param sends it (each_sent: an unset property reads 0).
bool zero_holds(const texture_pack::ManifestPass& decl, const ProgramVariant* vs, const ProgramVariant* ps, const Props& p) {
    static std::unordered_map<std::string, int32_t> prop_cache;
    int32_t id = -1;
    auto pit = prop_cache.find(decl.zero_property);
    if (pit != prop_cache.end()) {
        id = pit->second;
    } else {
        id = property_id(decl.zero_property);
        prop_cache.emplace(decl.zero_property, id);
    }
    if (!reads_param(vs, id) && !reads_param(ps, id)) return false;
    if (builtins().kind_of(id) != Builtins::None || derived(id).kind != Derived::None) return false;
    auto zero = [&](const CBParam& cp, const uint8_t* b, size_t room) {
        if (cp.matrix || cp.array_size > 0) return false;
        const int rows = std::clamp(cp.rows, 1, 4);
        for (int c = 0; c < 4; c++) {
            if (!(decl.mask >> c & 1)) continue;
            if (c >= rows || room < size_t(c + 1) * 4) return false;
            uint32_t bits;
            std::memcpy(&bits, b + 4 * c, 4);
            const bool integer = cp.type == 1 || cp.type == 5 || cp.type == 2;
            float f;
            std::memcpy(&f, &bits, 4);
            if (integer ? bits != 0 : f != 0.0f) return false;
        }
        return true;
    };
    return each_sent(vs, id, p, zero) && each_sent(ps, id, p, zero);
}

// A draw of `mesh` with `p`: its substitution, if _MainTex is a stand-in. pass_index < 0: the
// passes a camera draws. `it` is left as it is when the draw keeps the stand-in, which then
// decodes its source when bound.
void resolve_pack(Mesh* mesh, int submesh, const ShaderData& sd, int pass_index, const std::vector<std::string>& kw,
                  const Props& p, Item& it) {
    using texture_pack::Outcome;
    Texture* t = texture_of(builtins().main_tex, p);
    if (!texture_pack::is_stand_in(t) || !device()) return;
    auto* stand_in = static_cast<Texture2D*>(t);
    const SubShader* sub = sd.active();
    if (!sub) return;
    bool reads = false, to_page = true, other = false, independent = true;
    for (size_t i = 0; i < sub->passes.size(); i++) {
        const ShaderPass& pass = sub->passes[i];
        if (pass_index >= 0 ? int(i) != pass_index : !pass_drawn_by_camera(pass)) continue;
        const ProgramVariant *vs, *ps;
        if (!drawable(pass, sd, kw, vs, ps)) continue;
        const PassUse use = pass_use(vs, ps, t, p);
        if (use == PassUse::None) continue;
        reads = true;
        if (use == PassUse::Other) {
            other = true;
            break;
        }
        const texture_pack::ManifestPass* decl = declaration_for(vs, ps);
        if (!decl || !(decl->kind & texture_pack::kSamplesUV0)) to_page = false;
        if (!decl || !(decl->kind & texture_pack::kZeroIndependent) || !zero_holds(*decl, vs, ps, p)) independent = false;
    }
    if (!reads) return;  // nothing binds it, so nothing reads its texels
    it.stand_in = stand_in;
    if (other) {
        texture_pack::count(Outcome::DecodedPass, stand_in);
        return;
    }
    texture_pack::MapResult r = texture_pack::MapResult::Unsupported;
    if (to_page) {
        texture_pack::Mapping m;
        r = texture_pack::map(stand_in, mesh, submesh, stand_in->sampler(), m);
        if (r == texture_pack::MapResult::Mapped) {
            it.hold = std::move(m.mesh);
            it.mesh = it.hold.get();
            it.sub.prop = builtins().main_tex;
            it.sub.page = m.page;
            it.sub.sampler = m.sampler;
            return;  // counted when its page is acquired
        }
    }
    // Not to a page: only passes declared not to read the texture at these values may go without it.
    if (independent) {
        it.sub.prop = builtins().main_tex;
        it.sub.independent = true;
        texture_pack::count(Outcome::Independent, stand_in);
        return;
    }
    texture_pack::count(!to_page ? Outcome::DecodedPass
                        : r == texture_pack::MapResult::NoFrame ? Outcome::DecodedNoFrame
                                                                : Outcome::DecodedUnsupported,
                        stand_in);
}

// Pins the item's page before it is prepared. A page that can't be used sends the draw back to
// the source mesh and the stand-in, which then decodes its source. A page with no memory now sends
// this draw alone to the source mesh and a decode of the source made for this frame's draws
// (texture_pack::fallback); the stand-in stays one.
void acquire_item(Item& it, Mesh* source_mesh) {
    if (it.sub.page < 0) return;
    texture_pack::Acquire why;
    it.sub.gpu = texture_pack::acquire(it.sub.page, &why);
    if (it.sub.gpu) {
        texture_pack::count(texture_pack::Outcome::Redirected, it.stand_in);
        return;
    }
    it.mesh = source_mesh;
    it.hold.reset();
    if (why == texture_pack::Acquire::NoMemory) {
        texture_pack::count(texture_pack::Outcome::FallbackNoMemory, it.stand_in);
        it.sub.page = -1;
        it.sub.gpu = texture_pack::fallback(it.stand_in);  // null: the default texture, this draw only
        it.sub.sampler = it.stand_in->sampler();
        return;
    }
    texture_pack::count(texture_pack::Outcome::DecodedPage, it.stand_in);
    it.sub = Substitute();
}

}  // namespace detail

// Material keywords plus a draw's extra keywords, in a scratch vector reused across draws (draw_pass consumes it
// before the next draw: submission is synchronous and not re-entrant).
const std::vector<std::string>* merge_keywords(const std::vector<std::string>& material_kws,
                                               const std::vector<std::string>* extra) {
    if (!extra || extra->empty()) return &material_kws;
    static std::vector<std::string> merged;
    merged.assign(material_kws.begin(), material_kws.end());
    for (const std::string& kw : *extra)
        if (std::find(merged.begin(), merged.end(), kw) == merged.end()) merged.push_back(kw);
    return &merged;
}

namespace {

// Logs, once per shader, a ForwardBase pass drawn lit and what its programs read.
void note_lit_shader(const ShaderData& sd, const ShaderPass& pass, uint8_t reads) {
    static std::unordered_map<const ShaderData*, bool> seen;
    if (!seen.emplace(&sd, true).second) return;
    RLOG("light", "%s: pass '%s' is lit (reads%s%s%s%s%s)", sd.name.c_str(), pass.name.c_str(),
         (reads & 1) ? " light uniforms" : "", (reads & 2) ? " ambient SH" : "", (reads & 4) ? " light textures" : "",
         (reads & 0x07) ? "" : " no light input",
         (reads & kHasAddPass) ? "; has ForwardAdd" : "");
}

// A lit material's draws merge only when lighting can't change them for this camera (no light, and no non-zero
// ambient its programs read): then each renderer is drawn exactly as an unlit one. Otherwise every renderer has its
// own lights and is drawn on its own.
bool lit_batches_now(const Material::PassCache& pc) { return !pc.lit_base || !lighting_matters(pc.light_reads); }

bool pass_cache_matches(const Material::PassCache& pc, const Material* mat, const ShaderData& sd,
                        const SubShader* sub, const gfx::Device* dev, uint64_t global_gen) {
    return pc.shader_id == mat->shader->instance_id && pc.sd == &sd && pc.sub == sub && pc.dev == dev &&
           pc.global_kw_gen == global_gen && pc.mat_kw_ver == mat->keywords_version &&
           pc.mat_kw_count == mat->keywords.size();
}

// Resolves (and caches on Material) the single drawable pass's variants, paired programs, and
// batching eligibility for (mat, extra_keywords, camera_pass_only). Returns nullptr when
// extra_keywords has >1 entries (caller falls back to uncached lookup).
Material::PassCache* resolve_material_pass_cache(const Material* mat, const ShaderData& sd, const SubShader* sub,
                                                 const std::vector<std::string>* extra_keywords,
                                                 bool camera_pass_only, bool need_batch_flags) {
    const size_t extra_n = extra_keywords ? extra_keywords->size() : 0;
    if (extra_n > 1) return nullptr;
    const int slot = extra_n == 0 ? 0 : 1;
    if (!mat->pass_cache_) mat->pass_cache_ = std::make_unique<Material::PassCaches>();
    Material::PassCaches& pcs = *mat->pass_cache_;
    Material::PassCache& pc = pcs.slots[slot];
    const gfx::Device* dev = device();
    const uint64_t ggen = global_keywords_generation();
    const bool hit = pass_cache_matches(pc, mat, sd, sub, dev, ggen) &&
                     pc.camera_pass_only == camera_pass_only &&
                     (slot == 0 || pcs.slot1_extra_kw == (*extra_keywords)[0]);
    if (!hit) {
        pc.shader_id = mat->shader->instance_id;
        pc.sd = &sd;
        pc.sub = sub;
        pc.dev = dev;
        pc.global_kw_gen = ggen;
        pc.mat_kw_ver = mat->keywords_version;
        pc.mat_kw_count = mat->keywords.size();
        pc.camera_pass_only = camera_pass_only;
        if (slot == 1) pcs.slot1_extra_kw = (*extra_keywords)[0];
        pc.valid_single_pass = false;
        pc.single_pass_index = -1;
        pc.grab_pass_index = -1;
        pc.vs = nullptr;
        pc.ps = nullptr;
        pc.programs = PairPrograms();
        pc.batch_checked = false;
        pc.allows_cpu_xform = false;
        pc.allows_sprite_cpu_xform = false;
        pc.allows_geom_batch = false;
        pc.fwdadd_batch_state = 0;
        pc.drawable_pass_checked = false;
        pc.has_drawable_pass = false;
        pc.lit_base = false;
        pc.light_reads = 0;
        pc.vs_channel_mask = 0xffffu;
        pc.plan_direct.reset();
        pc.plan_sprite.reset();
        pc.plan_particle.reset();
        pc.plan_particle_tex.reset();

        const bool dev_grabs = dev && dev->grabs();
        int drawn = 0;
        int only_idx = -1;
        int grab_idx = -1;
        bool non_normal_pass = false;
        for (size_t i = 0; i < sub->passes.size(); ++i) {
            const ShaderPass& pass = sub->passes[i];
            if (camera_pass_only && !pass_drawn_by_camera(pass)) continue;
            if (pass.type == 2) {
                if (!dev_grabs) continue;  // GrabPass is a no-op on devices without mid-frame grabs (e.g. sceGxm)
                if (grab_idx < 0 && drawn == 0) {
                    grab_idx = int(i);
                    continue;
                }
                non_normal_pass = true;
                continue;
            }
            if (pass.type != 0) non_normal_pass = true;
            only_idx = int(i);
            ++drawn;
        }
        if (drawn == 1 && !non_normal_pass && only_idx >= 0) {
            const std::vector<std::string>* kws = merge_keywords(mat->keywords, extra_keywords);
            const ShaderPass& pass = sub->passes[size_t(only_idx)];
            const ProgramVariant* vs = select_variant(sd, pass.vs, *kws);
            const ProgramVariant* ps = select_variant(sd, pass.ps, *kws);
            if (vs && ps) {
                PairPrograms pp = pair_programs(*vs, *ps);
                pc.valid_single_pass = true;
                pc.single_pass_index = only_idx;
                pc.grab_pass_index = grab_idx;
                // Lit only where the camera draws it (other callers, uGUI, draw every pass as they find it), and only
                // when the programs read a light input or the shader adds light passes: a ForwardBase pass that
                // reads none (an unlit Shader Graph's) is an unlit pass.
                if (camera_pass_only && light_mode_of(pass) == LightMode::ForwardBase) {
                    const uint8_t r = classify_lit_pass(sd, *sub, pass, *kws);
                    pc.light_reads = uint8_t(r & ~kHasAddPass);
                    pc.lit_base = r != 0;
                }
                pc.vs = vs;
                pc.ps = ps;
                pc.programs = pp;
                pc.vs_channel_mask = compute_vs_channel_mask(pp.vs);
            }
        }
    }
    if (need_batch_flags && !pc.batch_checked) {
        pc.batch_checked = true;
        // Lit materials: see batches_now() (whether lights matter is the camera's, not the material's).
        if (pc.valid_single_pass && pc.grab_pass_index < 0 && !subshader_disables_batching(*sub) &&
            programs_allow_batching(pc.programs.vs, pc.programs.ps)) {
            pc.allows_geom_batch = true;
            const uint8_t xflags = programs_cpu_transform_flags(pc.vs, pc.ps);
            pc.allows_cpu_xform = (xflags & 1u) != 0;
            pc.allows_sprite_cpu_xform = (xflags & 2u) != 0;
            std::memcpy(pc.cpu_xform_order, pc.vs->canonical_transform_order, 3);
        } else {
            pc.allows_geom_batch = false;
            pc.allows_cpu_xform = false;
            pc.allows_sprite_cpu_xform = false;
        }
    }
    return &pc;
}

}  // namespace

bool material_allows_cpu_transform_batching(const Material* mat, bool camera_pass_only, bool flip_is_identity,
                                            uint8_t out_order[3]) {
    if (!batching_enabled() || !mat || mat->is_destroyed() || !mat->shader || mat->shader->is_destroyed() ||
        !mat->shader->data)
        return false;
    const ShaderData& sd = *mat->shader->data;
    const SubShader* sub = sd.active();
    if (!sub) return false;
    const Material::PassCache* pc = resolve_material_pass_cache(mat, sd, sub, nullptr, camera_pass_only, true);
    if (!pc || !lit_batches_now(*pc)) return false;
    const bool ok = flip_is_identity ? pc->allows_sprite_cpu_xform : pc->allows_cpu_xform;
    if (ok && out_order) std::memcpy(out_order, pc->cpu_xform_order, 3);
    return ok;
}

bool material_allows_geometry_batching(const Material* mat, const std::vector<std::string>* extra_keywords,
                                       bool camera_pass_only) {
    if (!batching_enabled() || !mat || mat->is_destroyed() || !mat->shader || mat->shader->is_destroyed() ||
        !mat->shader->data)
        return false;
    const ShaderData& sd = *mat->shader->data;
    const SubShader* sub = sd.active();
    if (!sub) return false;
    if (const Material::PassCache* pc =
            resolve_material_pass_cache(mat, sd, sub, extra_keywords, camera_pass_only, true)) {
        return pc->allows_geom_batch && lit_batches_now(*pc);
    }
    if (subshader_disables_batching(*sub)) return false;
    const gfx::Device* dev = device();
    const bool dev_grabs = dev && dev->grabs();
    const std::vector<std::string>* kws = merge_keywords(mat->keywords, extra_keywords);
    int drawn_passes = 0;
    for (const ShaderPass& pass : sub->passes) {
        if (camera_pass_only && !pass_drawn_by_camera(pass)) continue;
        if (pass.type == 2 && !dev_grabs) continue;
        if (pass.type != 0) return false;
        const ProgramVariant* vs = select_variant(sd, pass.vs, *kws);
        const ProgramVariant* ps = select_variant(sd, pass.ps, *kws);
        if (!vs || !ps) return false;
        PairPrograms pp = pair_programs(*vs, *ps);
        if (!programs_allow_batching(pp.vs, pp.ps)) return false;
        ++drawn_passes;
    }
    return drawn_passes == 1;
}

uint16_t material_vs_channel_mask(const Material* mat, const std::vector<std::string>* extra_keywords,
                                  bool camera_pass_only) {
    if (!mat || mat->is_destroyed() || !mat->shader || mat->shader->is_destroyed() || !mat->shader->data)
        return 0xffffu;
    const ShaderData& sd = *mat->shader->data;
    const SubShader* sub = sd.active();
    if (!sub) return 0xffffu;
    if (const Material::PassCache* pc =
            resolve_material_pass_cache(mat, sd, sub, extra_keywords, camera_pass_only, false)) {
        return pc->valid_single_pass ? pc->vs_channel_mask : 0xffffu;
    }
    return 0xffffu;
}

bool material_writes_depth_or_stencil(const Material* mat, bool camera_pass_only) {
    if (!mat || mat->is_destroyed() || !mat->shader || mat->shader->is_destroyed() || !mat->shader->data) return true;
    const ShaderData& sd = *mat->shader->data;
    const SubShader* sub = sd.active();
    if (!sub) return true;
    const gfx::Device* dev = device();
    const bool dev_grabs = dev && dev->grabs();
    const Props props{nullptr, &mat->props, &sd, nullptr};
    for (const ShaderPass& pass : sub->passes) {
        if (camera_pass_only && !pass_drawn_by_camera(pass)) continue;
        if (pass.type == 2 && !dev_grabs) continue;
        if (pass.type != 0) return true;
        gfx::PipelineState st = resolve_state(pass.state, props, false);
        apply_engine_stencil(st, g_stencil_override, g_reserved_stencil_bits);
        if (st.zwrite) return true;
        if (st.stencil.enabled && st.stencil.write_mask != 0) {
            auto face_writes = [](const gfx::StencilFace& f) {
                return f.pass != 0 || f.fail != 0 || f.zfail != 0;
            };
            if (face_writes(st.stencil.front) || face_writes(st.stencil.back)) return true;
        }
    }
    return false;
}

void material_vertex_offset(const Material* mat, float& out_x, float& out_y) {
    out_x = 0.0f;
    out_y = 0.0f;
    if (!mat || mat->is_destroyed()) return;
    static const int32_t kPropX = property_id("_VertexOffsetX");
    static const int32_t kPropY = property_id("_VertexOffsetY");
    const ShaderData* sd = (mat->shader && !mat->shader->is_destroyed()) ? mat->shader->data.get() : nullptr;
    auto read_float = [&](int32_t prop) -> float {
        if (const PropValue* pv = mat->props.find(prop)) return pv->as_float();
        if (sd) {
            if (const ShaderProperty* sp = sd->property(prop)) return sp->def[0];
        }
        return 0.0f;
    };
    out_x = read_float(kPropX);
    out_y = read_float(kPropY);
}

bool material_may_displace_ui_vertices(const Material* mat, const std::vector<std::string>* extra_keywords,
                                       bool* out_watch_vertex_offset) {
    if (out_watch_vertex_offset) *out_watch_vertex_offset = false;
    if (!mat || mat->is_destroyed() || !mat->shader || mat->shader->is_destroyed() || !mat->shader->data) return true;
    const ShaderData& sd = *mat->shader->data;
    const SubShader* sub = sd.active();
    if (!sub) return true;
    const Material::PassCache* pc = resolve_material_pass_cache(mat, sd, sub, extra_keywords, false, false);
    if (!pc || !pc->valid_single_pass || !pc->vs) return true;
    if (!pc->vs->textures.empty()) return true;

    static const int32_t kPropVOffX = property_id("_VertexOffsetX");
    static const int32_t kPropVOffY = property_id("_VertexOffsetY");
    static const int32_t kPropTime = property_id("_Time");
    static const int32_t kPropSinTime = property_id("_SinTime");
    static const int32_t kPropCosTime = property_id("_CosTime");

    bool vs_reads_voff = false;
    for (const CBLayout& cb : pc->vs->cbs) {
        for (const CBParam& cp : cb.params) {
            if (cp.prop == kPropTime || cp.prop == kPropSinTime || cp.prop == kPropCosTime) return true;
            if (cp.prop == kPropVOffX || cp.prop == kPropVOffY) vs_reads_voff = true;
        }
    }

    const std::string& sname = !sd.name.empty() ? sd.name : mat->shader->name;
    const bool is_tmp = (sname.rfind("TextMeshPro/", 0) == 0);
    if (is_tmp || vs_reads_voff) {
        if (out_watch_vertex_offset) *out_watch_vertex_offset = true;
        float vx = 0.0f, vy = 0.0f;
        material_vertex_offset(mat, vx, vy);
        if (vx != 0.0f || vy != 0.0f) return true;
        return !is_tmp;
    }

    if (pc->vs->canonical_object_transform) return false;
    if (sname == "UI/Default" || sname == "UI/DefaultETC1" || sname == "UI/Default Font" || sname == "Sprites/Default") {
        return false;
    }
    return true;
}

bool reserve_transient_bytes(gfx::BufferKind kind, size_t bytes, bool allow_rollover,
                             gfx::Buffer*& out_buf, uint32_t& out_offset) {
    if (!bytes) return false;
    const size_t off = ring_reserve(kind, bytes, allow_rollover);
    if (off == SIZE_MAX) return false;
    out_buf = g_ring[int(kind)].buf.get();
    out_offset = uint32_t(off);
    return true;
}

bool upload_transient_bytes(gfx::BufferKind kind, const void* data, size_t bytes,
                            gfx::Buffer*& out_buf, uint32_t& out_offset) {
    if (!data || !bytes) return false;
    const size_t off = ring_write(kind, data, bytes);
    if (off == SIZE_MAX) return false;
    out_buf = g_ring[int(kind)].buf.get();
    out_offset = uint32_t(off);
    return out_buf != nullptr;
}

uint64_t transient_ring_epoch(gfx::BufferKind kind) { return g_ring[int(kind)].epoch; }

void end_transient_ring_frame_for_test() { rings_end_frame(device()); }

bool constant_white_color_buffer(gfx::Buffer*& out_buf) {
    gfx::Device* dev = device();
    static gfx::Device* buf_dev = nullptr;
    static std::unique_ptr<gfx::Buffer>& buf = *new std::unique_ptr<gfx::Buffer>();  // never destroyed (exit order)
    if (buf_dev != dev || !buf) {
        const float data[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        buf = dev ? dev->create_buffer(gfx::BufferKind::Vertex, sizeof data, data, gfx::BufferUsage::Static) : nullptr;
        buf_dev = dev;
    }
    out_buf = buf.get();
    return out_buf != nullptr;
}

bool upload_transient_constant_color(const Color& color, gfx::Buffer*& out_buf, uint32_t& out_offset) {
    struct Entry {
        uint32_t bits[4];
        uint32_t offset = 0;
        uint32_t hash = 0;
    };
    constexpr int kCap = 64;
    constexpr int kSlots = 128;
    constexpr uint8_t kEmpty = 0xffu;
    static_assert(kCap <= 254 && (kSlots & (kSlots - 1)) == 0 && kSlots >= kCap * 2,
                  "constant color cache table sizing");

    static Entry entries[kCap];
    static uint8_t slots[kSlots];
    static int count = 0;
    static int next = 0;
    static int cached_frame = -1;
    static uint64_t cached_gen = 0;
    static uint64_t cached_epoch = 0;

    uint32_t bits[4];
    std::memcpy(bits, &color, sizeof(bits));
    uint32_t hash = bits[0] ^ (bits[1] * 0x9e3779b1u) ^ (bits[2] * 0x85ebca77u) ^ (bits[3] * 0xc2b2ae3du);
    hash ^= hash >> 16;
    hash *= 0x7feb352du;
    hash ^= hash >> 15;

    const Ring& vr = g_ring[int(gfx::BufferKind::Vertex)];
    gfx::Buffer* cur_buf = vr.buf.get();
    const uint64_t cur_gen = vr.buffer_gen;
    const uint64_t cur_epoch = vr.epoch;
    if (cached_frame == g_frame && cur_buf && cached_gen != 0 && cached_gen == cur_gen && cached_epoch == cur_epoch) {
        size_t s = hash & (kSlots - 1);
        while (slots[s] != kEmpty) {
            const Entry& e = entries[slots[s]];
            if (e.bits[0] == bits[0] && e.bits[1] == bits[1] && e.bits[2] == bits[2] && e.bits[3] == bits[3]) {
                out_buf = cur_buf;
                out_offset = e.offset;
                return true;
            }
            s = (s + 1) & (kSlots - 1);
        }
    } else {
        std::memset(slots, kEmpty, sizeof(slots));
        count = 0;
        next = 0;
        cached_frame = g_frame;
        cached_gen = cur_buf ? cur_gen : 0;
        cached_epoch = cur_buf ? cur_epoch : 0;
    }

    const size_t off = ring_write(gfx::BufferKind::Vertex, &color, sizeof(Color));
    if (off == SIZE_MAX) return false;
    cur_buf = vr.buf.get();
    const uint64_t new_gen = vr.buffer_gen;
    const uint64_t new_epoch = vr.epoch;
    if (!cur_buf) return false;
    if (cached_gen != new_gen || cached_epoch != new_epoch) {
        std::memset(slots, kEmpty, sizeof(slots));
        count = 0;
        next = 0;
        cached_gen = new_gen;
        cached_epoch = new_epoch;
    }
    const uint8_t idx = uint8_t(next);
    const bool evicting = (count == kCap);
    entries[idx] = {{bits[0], bits[1], bits[2], bits[3]}, uint32_t(off), hash};
    next = (next + 1) % kCap;
    if (!evicting) {
        ++count;
        size_t s = hash & (kSlots - 1);
        while (slots[s] != kEmpty) s = (s + 1) & (kSlots - 1);
        slots[s] = idx;
    } else {
        std::memset(slots, kEmpty, sizeof(slots));
        for (int i = 0; i < kCap; ++i) {
            size_t s = entries[i].hash & (kSlots - 1);
            while (slots[s] != kEmpty) s = (s + 1) & (kSlots - 1);
            slots[s] = uint8_t(i);
        }
    }
    out_buf = cur_buf;
    out_offset = uint32_t(off);
    return true;
}

bool submit_transient_draw(const TransientDraw& draw) {
    sync_deferred_blit_for_draw();
    gfx::Device* dev = device();
    if (!dev || !draw.material || draw.material->is_destroyed() || !draw.material->shader ||
        draw.material->shader->is_destroyed() || !draw.material->shader->data)
        return false;
    if (!draw.streams || draw.stream_count <= 0 || draw.index_count == 0) return false;
    const ShaderData& sd = *draw.material->shader->data;
    const SubShader* sub = sd.active();
    if (!sub) return false;
    if (!material_has_drawable_pass(draw.material, draw.camera_pass_only, draw.extra_keywords)) return false;

    constexpr int kMaxStreams = 16;
    const int n = std::min(draw.stream_count, kMaxStreams);
    size_t vbytes = 0;
    size_t offsets[kMaxStreams] = {};
    uint32_t gpu_strides[kMaxStreams] = {};
    for (int i = 0; i < n; i++) {
        const TransientStream& ts = draw.streams[i];
        if (!ts.data || ts.vertex_count == 0 || ts.stride == 0) return false;
        gpu_strides[i] = (ts.stride + 3u) & ~3u;
        offsets[i] = vbytes;
        vbytes += (size_t(ts.vertex_count) * gpu_strides[i] + 15) & ~size_t(15);
    }

    static std::vector<uint8_t> vstage;
    size_t voff = SIZE_MAX;
    if (n == 1 && gpu_strides[0] == draw.streams[0].stride) {
        voff = ring_write(gfx::BufferKind::Vertex, draw.streams[0].data,
                          size_t(draw.streams[0].vertex_count) * draw.streams[0].stride);
    } else {
        vstage.resize(vbytes);
        for (int i = 0; i < n; i++) {
            const TransientStream& ts = draw.streams[i];
            uint8_t* dst = vstage.data() + offsets[i];
            if (gpu_strides[i] == ts.stride) {
                std::memcpy(dst, ts.data, size_t(ts.vertex_count) * ts.stride);
            } else {
                const auto* src = static_cast<const uint8_t*>(ts.data);
                const uint32_t pad = gpu_strides[i] - ts.stride;
                for (uint32_t v = 0; v < ts.vertex_count; v++) {
                    std::memcpy(dst + size_t(v) * gpu_strides[i], src + size_t(v) * ts.stride, ts.stride);
                    std::memset(dst + size_t(v) * gpu_strides[i] + ts.stride, 0, pad);
                }
            }
        }
        voff = ring_write(gfx::BufferKind::Vertex, vstage.data(), vstage.size());
    }
    if (voff == SIZE_MAX) return false;

    gfx::VertexAttrib attribs[kMaxStreams];
    gfx::DrawCall call;
    for (int i = 0; i < n; i++) {
        attribs[i] = draw.streams[i].attrib;
        attribs[i].stream = uint8_t(i);
        call.streams[i] = {g_ring[0].buf.get(), gpu_strides[i], uint32_t(voff + offsets[i])};
    }
    call.attribs = attribs;
    call.attrib_count = n;
    call.stream_count = n;
    call.topology = draw.topology;
    call.index_count = draw.index_count;

    if (draw.indices) {
        size_t elem = draw.index32 ? 4 : 2;
        size_t ioff = ring_write(gfx::BufferKind::Index, draw.indices, size_t(draw.index_count) * elem);
        if (ioff == SIZE_MAX) return false;
        call.index_buffer = g_ring[1].buf.get();
        call.index32 = draw.index32;
        call.first_index = uint32_t(ioff / elem);
    }

    return submit_draw_call(draw.material, draw.override_props, draw.extra_keywords, draw.world, draw.camera_pass_only,
                            call);
}

// Compiled per-material single-pass binding plan: pre-bakes static/default/global CB templates,
// O(1) material property indices, pre-resolved pipeline state, and split per-camera / per-time /
// per-draw builtin patches so repeated draws skip memset, PropertySheet lookup, and resolve_state.
struct Material::PassDrawPlan {
    struct StageCB {
        struct OvrCache {
            static constexpr size_t kSlots = 4;
            struct Entry {
                uint64_t hash = 0;
                uint64_t version = 0;
                uint32_t last_use = 0;
                std::vector<uint8_t> bytes;
            };
            uint32_t tick = 0;
            Entry slots[kSlots];
        };
        gfx::Stage stage = gfx::Stage::Vertex;
        int slot = -1;
        bool has_per_draw_patch = false;
        uint64_t version = 0;
        std::vector<uint8_t> bytes;
        std::unique_ptr<OvrCache> ovr_cache;

        StageCB() = default;
        StageCB(const StageCB& o)
            : stage(o.stage),
              slot(o.slot),
              has_per_draw_patch(o.has_per_draw_patch),
              version(o.version),
              bytes(o.bytes) {}
        StageCB& operator=(const StageCB& o) {
            if (this != &o) {
                stage = o.stage;
                slot = o.slot;
                has_per_draw_patch = o.has_per_draw_patch;
                version = o.version;
                bytes = o.bytes;
                ovr_cache.reset();
            }
            return *this;
        }
        StageCB(StageCB&&) noexcept = default;
        StageCB& operator=(StageCB&&) noexcept = default;
    };
    struct EnvPatch {
        uint16_t cb_idx = 0;
        const CBParam* cp = nullptr;
    };
    struct MatPatch {
        uint16_t cb_idx = 0;
        uint32_t prop_idx = 0;
        const CBParam* cp = nullptr;
    };
    struct TexelPatch {
        uint16_t cb_idx = 0;
        int32_t mat_idx = -1;
        int32_t base_prop = -1;
        bool is_sprite_main = false;
        int last_w = -1;
        int last_h = -1;
        const CBParam* cp = nullptr;
    };
    struct TexPlan {
        enum Kind : uint8_t { SpriteMain, MatProp, Global, DefaultOnly, LightTexture } kind = DefaultOnly;
        gfx::Stage stage = gfx::Stage::Fragment;
        int slot = 0;
        int sampler_slot = -1;
        int32_t mat_idx = -1;
        int32_t prop = -1;
        gfx::Texture* default_gpu = nullptr;
        int32_t global_idx = -1;
        uint64_t global_layout_ver = ~uint64_t(0);
        // Cached resolved (Texture*, gfx::Texture*, gfx::Sampler) for steady-state MatProp / Global /
        // DefaultOnly slots, validated against props version, texture_state_generation(), and Texture2D flags.
        uint64_t cached_props_ver = ~uint64_t(0);
        uint64_t cached_tex_gen = ~uint64_t(0);
        uint64_t cached_graveyard_epoch = ~uint64_t(0);
        Texture* cached_tex = nullptr;
        gfx::Texture* cached_gpu = nullptr;
        gfx::Sampler cached_sampler{};
        uint32_t cached_touch_frame = 0;
        bool cached_valid = false;
    };
    struct InlineSmp {
        gfx::Stage stage = gfx::Stage::Fragment;
        int slot = 0;
        gfx::Sampler sampler;
    };
    struct MatStateDep {
        uint32_t prop_idx = 0;
        float value = 0.0f;
    };
    struct GlobalDep {
        int32_t prop = -1;
        int32_t gidx = -1;
        uint64_t last_slot_ver = 0;
        bool present = false;
        bool is_tex = false;
        bool needs_st = false;
        bool rebuild_on_presence_change = false;
    };
    struct GlobalPatch {
        enum Kind : uint8_t { Direct = 0, DerivedST = 1, DerivedHDR = 2 };
        uint16_t cb_idx = 0;
        uint16_t dep_idx = 0;
        int16_t override_dep = -1;
        Kind kind = Direct;
        const CBParam* cp = nullptr;
    };
    struct GlobalStateDep {
        uint16_t dep_idx = 0;
        bool present = false;
        float value = 0.0f;
    };
    struct ParamEntry {
        int32_t prop = -1;  // cp.prop (when derived_kind == 0) or cp.derived_base (when derived_kind != 0)
        uint16_t cb_idx = 0;
        uint8_t derived_kind = 0;
        const CBParam* cp = nullptr;
    };

    struct Layout {
        bool draw_reads_camera = false;
        bool draw_reads_inverse = false;
        bool reads_cam_clip_params = false;
        bool reads_cam_pos = false;
        uint16_t vs_cb_count = 0;
        uint16_t vs_texel_count = 0;
        uint16_t vs_tex_count = 0;
        uint16_t vs_smp_count = 0;
        uint64_t global_dep_bloom = 0;
        std::vector<EnvPatch> per_cam_env_patches;
        std::vector<EnvPatch> per_time_env_patches;
        std::vector<EnvPatch> per_ambient_patches;  // UnityPerFrame ambient colors (all passes)
        std::vector<EnvPatch> per_draw_env_patches;
        std::vector<EnvPatch> per_light_patches;  // lit plans: the light uniforms, rewritten when the light block changes
        std::vector<MatPatch> mat_patches;
        std::vector<MatPatch> mat_st_patches;
        std::vector<InlineSmp> inline_samplers;
        std::vector<GlobalPatch> global_patches;
        std::vector<int32_t> read_props;
        std::vector<int32_t> state_props;
        std::vector<ParamEntry> param_index;
    };

    bool reads_prop(int32_t id) const {
        return layout && std::binary_search(layout->read_props.begin(), layout->read_props.end(), id);
    }
    bool reads_state_prop(int32_t id) const {
        return layout && std::binary_search(layout->state_props.begin(), layout->state_props.end(), id);
    }

    uint64_t build_gen = 0;
    uint64_t mat_layout_ver = 0;
    uint64_t mat_props_ver = 0;
    uint64_t global_layout_ver = ~uint64_t(0);
    uint64_t global_props_ver = 0;
    uint64_t global_write_gen = 0;
    uint64_t last_cam_ver = 0;
    uint64_t last_cam_pos_ver = 0;
    uint64_t last_draw_cam_ver = 0;
    float last_cam_near = 0.0f;
    float last_cam_far = 0.0f;
    float last_cam_ortho_size = 0.0f;
    bool last_cam_ortho = false;
    // Direct draws without a transform-cache handle can reuse derived matrices
    // across submeshes and repeated passes. The caller's address can be reused.
    Matrix4 last_direct_world{};
    bool has_direct_world = false;
    bool last_world_identity = false;
    uint32_t last_world_tcache_epoch = 0;
    uint32_t last_world_ver = 0;
    bool has_time_stamp = false;
    uint32_t last_time_bits = 0;
    uint32_t last_dt_bits = 0;

    gfx::PipelineState base_state{};
    std::shared_ptr<const Layout> layout;
    std::vector<StageCB> cbs;
    std::vector<gfx::Device::BorrowedCB> borrowed_cbs;
    uint64_t last_ambient_ver = 0;
    uint64_t last_light_ver = ~uint64_t(0);

    inline void bump_cb(size_t i, uint64_t v) {
        cbs[i].version = v;
        if (i < borrowed_cbs.size()) borrowed_cbs[i].version = v;
    }
    inline void refresh_borrowed_cbs() {
        borrowed_cbs.resize(cbs.size());
        for (size_t i = 0; i < cbs.size(); ++i) {
            borrowed_cbs[i] = {cbs[i].bytes.data(), cbs[i].bytes.size(), cbs[i].version, cbs[i].stage, cbs[i].slot};
        }
    }
    std::vector<TexelPatch> texel_patches;
    std::vector<TexPlan> textures;
    std::vector<MatStateDep> mat_state_deps;
    std::vector<GlobalDep> global_deps;
    std::vector<GlobalStateDep> global_state_deps;
};

void Material::PassDrawPlanDeleter::operator()(Material::PassDrawPlan* p) const { delete p; }

namespace {

bool draw_plan_enabled() {
    static const bool on = env_switch("RADICAL_DRAW_PLAN", true);
    return on;
}

struct PlainSpriteIds {
    int32_t main_tex;
    int32_t alpha_tex;
    int32_t enable_ext_alpha;
    int32_t renderer_color;
    int32_t flip;
    PropertySheet state_sheet;
    PlainSpriteIds()
        : main_tex(builtins().main_tex),
          alpha_tex(property_id("_AlphaTex")),
          enable_ext_alpha(property_id("_EnableExternalAlpha")),
          renderer_color(property_id("_RendererColor")),
          flip(property_id("_Flip")) {
        const float one[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        state_sheet.set_texture(main_tex, nullptr);
        state_sheet.set_float(enable_ext_alpha, 0.0f);
        state_sheet.set_vector(renderer_color, one);
        state_sheet.set_vector(flip, one);
    }
    bool is_override(int32_t id) const {
        return id == main_tex || id == enable_ext_alpha || id == renderer_color || id == flip;
    }
};

const PlainSpriteIds& plain_sprite_ids() {
    static PlainSpriteIds ids;
    return ids;
}

inline uint64_t hash_cb_bytes(const uint8_t* data, size_t sz) {
    uint64_t h = 14695981039346656037ull;
    size_t i = 0;
    for (; i + 8 <= sz; i += 8) {
        uint64_t w = 0;
        std::memcpy(&w, data + i, 8);
        h ^= w;
        h *= 1099511628211ull;
    }
    for (; i < sz; ++i) {
        h ^= uint64_t(data[i]);
        h *= 1099511628211ull;
    }
    return h;
}

// Binds an MPB/override-patched constant buffer via set_constants_borrowed with a stable content
// version cached on `cb` (4-entry LRU, exact memcmp-verified so stack-reused PropertySheets can
// never alias). Lets Vita GxmDevice::ProgramUbCache and D3D11Device skip redundant CB uploads.
// Per-draw matrix CBs with non-identity world transforms vary every draw, so bypass the 4-entry
// cache there to avoid hashing/evicting unique world matrices while keeping it for fragment CBs,
// material-only VS CBs, and world_is_identity batched draws.
inline void bind_overridden_cb(gfx::Device* dev, Material::PassDrawPlan::StageCB& cb, const uint8_t* patched,
                               size_t sz, bool world_is_identity) {
    if (cb.has_per_draw_patch && !world_is_identity) {
        dev->set_constants(cb.stage, cb.slot, patched, sz);
        return;
    }
    if (sz == cb.bytes.size() && (sz == 0 || std::memcmp(patched, cb.bytes.data(), sz) == 0)) {
        dev->set_constants_borrowed(cb.stage, cb.slot, cb.bytes.data(), sz, cb.version);
        return;
    }
    const uint64_t h = hash_cb_bytes(patched, sz);
    if (!cb.ovr_cache) cb.ovr_cache = std::make_unique<Material::PassDrawPlan::StageCB::OvrCache>();
    auto& cache = *cb.ovr_cache;
    size_t victim = 0;
    uint32_t oldest_age = 0;
    bool have_empty = false;
    for (size_t s = 0; s < Material::PassDrawPlan::StageCB::OvrCache::kSlots; ++s) {
        auto& e = cache.slots[s];
        if (e.version != 0 && e.hash == h && e.bytes.size() == sz &&
            (sz == 0 || std::memcmp(e.bytes.data(), patched, sz) == 0)) {
            e.last_use = ++cache.tick;
            dev->set_constants_borrowed(cb.stage, cb.slot, e.bytes.data(), sz, e.version);
            return;
        }
        if (!have_empty) {
            if (e.version == 0) {
                victim = s;
                have_empty = true;
            } else {
                const uint32_t age = cache.tick - e.last_use;
                if (s == 0 || age > oldest_age) {
                    oldest_age = age;
                    victim = s;
                }
            }
        }
    }
    auto& dst = cache.slots[victim];
    dst.bytes.assign(patched, patched + sz);
    dst.hash = h;
    dst.version = next_cb_version();
    dst.last_use = ++cache.tick;
    dev->set_constants_borrowed(cb.stage, cb.slot, dst.bytes.data(), sz, dst.version);
}

inline void zero_param_registers(const CBParam& cp, uint8_t* buf, size_t size);

uint64_t g_pass_draw_plan_builds = 0;

uint16_t plan_add_global_dep(Material::PassDrawPlan& plan, int32_t prop_id, bool needs_st = false,
                             bool rebuild_on_presence = false) {
    for (size_t i = 0; i < plan.global_deps.size(); ++i) {
        if (plan.global_deps[i].prop == prop_id) {
            plan.global_deps[i].needs_st |= needs_st;
            plan.global_deps[i].rebuild_on_presence_change |= rebuild_on_presence;
            return uint16_t(i);
        }
    }
    const PropertySheet& gp = global_properties();
    Material::PassDrawPlan::GlobalDep dep;
    dep.prop = prop_id;
    dep.needs_st = needs_st;
    dep.rebuild_on_presence_change = rebuild_on_presence;
    const size_t idx = gp.find_index(prop_id);
    if (idx != SIZE_MAX) {
        dep.gidx = int32_t(idx);
        dep.present = true;
        dep.last_slot_ver = gp.slot_value_version(idx);
        dep.is_tex = (gp.all()[idx].second.type() == PropValue::Type::Texture);
    }
    const uint16_t out_idx = uint16_t(plan.global_deps.size());
    plan.global_deps.push_back(dep);
    return out_idx;
}

// Updates a PassDrawPlan's global CB/state patches in-place when global_properties() changes.
// Returns false only if a tracked property's presence changed in a way that requires rebuilding
// the plan (e.g. direct global override of a derived _TexelSize or material-derived _ST/_HDR).
bool update_plan_globals(Material::PassDrawPlan& plan, const Material* material, const ShaderData& sd,
                         const ShaderPass& pass, bool plain_sprite) {
    const PropertySheet& gp = global_properties();
    const uint64_t gp_vver = gp.value_version();
    if (plan.global_props_ver == gp_vver) return true;
    const uint64_t gp_lver = gp.layout_version();
    if (plan.global_deps.empty()) {
        plan.global_layout_ver = gp_lver;
        plan.global_props_ver = gp_vver;
        return true;
    }
    if (plan.global_layout_ver == gp_lver &&
        gp.recent_value_changes_disjoint(plan.global_props_ver, plan.layout->global_dep_bloom)) {
        plan.global_props_ver = gp_vver;
        return true;
    }
    if (plan.global_layout_ver != gp_lver) {
        for (auto& dep : plan.global_deps) {
            const size_t idx = gp.find_index(dep.prop);
            dep.gidx = (idx != SIZE_MAX) ? int32_t(idx) : -1;
        }
        plan.global_layout_ver = gp_lver;
    }

    const auto& gall = gp.all();
    const size_t n_deps = plan.global_deps.size();
    uint64_t dirty_mask = 0;
    static std::vector<uint8_t> dirty_big;
    if (n_deps > 64) dirty_big.assign(n_deps, 0);
    bool any_dirty = false;
    auto mark_dirty = [&](size_t di) {
        any_dirty = true;
        if (di < 64) dirty_mask |= (uint64_t(1) << di);
        else dirty_big[di] = 1;
    };
    auto is_dirty = [&](size_t di) -> bool {
        return di < 64 ? ((dirty_mask >> di) & 1ull) != 0 : dirty_big[di] != 0;
    };

    for (size_t di = 0; di < n_deps; ++di) {
        auto& dep = plan.global_deps[di];
        const bool now_present = dep.gidx >= 0;
        if (dep.rebuild_on_presence_change && now_present != dep.present) return false;
        if (now_present) {
            const uint64_t cur_sv = gp.slot_value_version(size_t(dep.gidx));
            if (dep.present && dep.last_slot_ver == cur_sv) continue;
            const bool now_tex = (gall[size_t(dep.gidx)].second.type() == PropValue::Type::Texture);
            const bool changed = !dep.present || (now_tex != dep.is_tex) || !now_tex || dep.needs_st;
            dep.present = true;
            dep.is_tex = now_tex;
            dep.last_slot_ver = cur_sv;
            if (changed) mark_dirty(di);
        } else if (dep.present) {
            dep.present = false;
            dep.is_tex = false;
            dep.last_slot_ver = 0;
            mark_dirty(di);
        }
    }

    if (any_dirty) {
        uint64_t dirty_cbs = 0;
        static std::vector<uint8_t> dirty_cbs_big;
        const size_t n_cbs = plan.cbs.size();
        if (n_cbs > 64) dirty_cbs_big.assign(n_cbs, 0);
        auto touch_cb = [&](uint16_t ci) {
            if (ci < 64) dirty_cbs |= (uint64_t(1) << ci);
            else dirty_cbs_big[ci] = 1;
        };

        for (const auto& gp_patch : plan.layout->global_patches) {
            const bool dep_hit = is_dirty(gp_patch.dep_idx);
            const bool ovr_hit = gp_patch.override_dep >= 0 && is_dirty(size_t(gp_patch.override_dep));
            if (!dep_hit && !ovr_hit) continue;
            auto& cb = plan.cbs[gp_patch.cb_idx];
            uint8_t* dst = cb.bytes.data();
            const size_t sz = cb.bytes.size();
            if (gp_patch.kind == Material::PassDrawPlan::GlobalPatch::Direct) {
                const auto& dep = plan.global_deps[gp_patch.dep_idx];
                if (dep.present && !dep.is_tex) {
                    write_prop_value_fast(*gp_patch.cp, gall[size_t(dep.gidx)].second, dst, sz);
                } else {
                    zero_param_registers(*gp_patch.cp, dst, sz);
                }
            } else {
                const auto* ovr_dep = gp_patch.override_dep >= 0 ? &plan.global_deps[size_t(gp_patch.override_dep)] : nullptr;
                if (ovr_dep && ovr_dep->present) {
                    if (!ovr_dep->is_tex) {
                        write_prop_value_fast(*gp_patch.cp, gall[size_t(ovr_dep->gidx)].second, dst, sz);
                    } else {
                        zero_param_registers(*gp_patch.cp, dst, sz);
                    }
                } else if (gp_patch.kind == Material::PassDrawPlan::GlobalPatch::DerivedST) {
                    const auto& bdep = plan.global_deps[gp_patch.dep_idx];
                    float st[4] = {1.0f, 1.0f, 0.0f, 0.0f};
                    if (bdep.present) gall[size_t(bdep.gidx)].second.copy_st(st);
                    write_fast_vec(*gp_patch.cp, st, dst, sz);
                } else {
                    const float hdr[4] = {1.0f, 1.0f, 0.0f, 0.0f};
                    write_fast_vec(*gp_patch.cp, hdr, dst, sz);
                }
            }
            touch_cb(gp_patch.cb_idx);
        }

        if (n_cbs <= 64) {
            uint64_t m = dirty_cbs;
            if (m) ++plan.global_write_gen;
            while (m) {
                const uint32_t bit = uint32_t(__builtin_ctzll(m));
                m &= m - 1ull;
                plan.bump_cb(bit, next_cb_version());
            }
        } else {
            bool any_cb = false;
            for (size_t ci = 0; ci < n_cbs; ++ci) {
                if (dirty_cbs_big[ci]) {
                    plan.bump_cb(ci, next_cb_version());
                    any_cb = true;
                }
            }
            if (any_cb) ++plan.global_write_gen;
        }

        if (!plan.global_state_deps.empty()) {
            bool state_changed = false;
            for (auto& gsd : plan.global_state_deps) {
                if (!is_dirty(gsd.dep_idx)) continue;
                const auto& dep = plan.global_deps[gsd.dep_idx];
                const float cur = dep.present ? gall[size_t(dep.gidx)].second.as_float() : 0.0f;
                if (dep.present != gsd.present || std::memcmp(&cur, &gsd.value, sizeof(float)) != 0) {
                    gsd.present = dep.present;
                    gsd.value = cur;
                    state_changed = true;
                }
            }
            if (state_changed) {
                const Props state_props{plain_sprite ? &plain_sprite_ids().state_sheet : nullptr, &material->props,
                                        &sd, nullptr};
                plan.base_state = resolve_state(pass.state, state_props, false);
            }
        }
    }

    plan.global_props_ver = gp_vver;
    return true;
}

enum class DrawPlanKind : uint8_t { Direct, PlainSprite, PlainParticle, PlainParticleTex };

void build_pass_draw_plan(Material::PassDrawPlan& plan, const Material* material, const ShaderData& sd,
                          const ShaderPass& pass, const ProgramVariant& vs, const ProgramVariant& ps,
                          const PairPrograms& programs, DrawPlanKind kind, bool lit) {
    ensure_param_meta(vs);
    ensure_param_meta(ps);
    plan = Material::PassDrawPlan{};
    ++g_pass_draw_plan_builds;
    static uint64_t g_plan_build_gen = 1;
    plan.build_gen = g_plan_build_gen++;

    const bool plain_sprite = (kind == DrawPlanKind::PlainSprite);
    const bool plain_particle = (kind == DrawPlanKind::PlainParticle || kind == DrawPlanKind::PlainParticleTex);
    const bool override_main_tex = (kind == DrawPlanKind::PlainSprite || kind == DrawPlanKind::PlainParticleTex);
    const PlainSpriteIds& sids = plain_sprite_ids();
    const PropertySheet& mprops = material->props;
    const auto& mall = mprops.all();
    const PropertySheet& gprops = global_properties();
    const bool particle_need_rc = plain_particle && (mprops.find_index(sids.renderer_color) == SIZE_MAX);
    const bool particle_need_fl = plain_particle && (mprops.find_index(sids.flip) == SIZE_MAX);
    auto is_particle_override = [&](int32_t prop) {
        if (override_main_tex && prop == sids.main_tex) return true;
        if (particle_need_rc && prop == sids.renderer_color) return true;
        if (particle_need_fl && prop == sids.flip) return true;
        return false;
    };
    const Props state_props{plain_sprite ? &sids.state_sheet : nullptr, &mprops, &sd, nullptr};

    auto lo = std::make_shared<Material::PassDrawPlan::Layout>();
    auto& lay = *lo;

    auto rec_read_prop = [&](int32_t pid) {
        if (pid >= 0) lay.read_props.push_back(pid);
    };

    auto add_stage = [&](gfx::Stage stage, const ProgramVariant& v) {
        const gfx::Program* stage_prog = stage == gfx::Stage::Vertex ? programs.vs : programs.ps;
        // Sprite plans can be replayed with alternate grid/spot shaders. Only
        // prune plans submitted with the exact pair whose reads we queried.
        const gfx::Program* fixed = kind == DrawPlanKind::Direct ? stage_prog : nullptr;
        const gfx::Program* paired_vs = stage == gfx::Stage::Fragment ? programs.vs : nullptr;
        for (const CBLayout& cb : v.cbs) {
            if (cb.slot < 0 || cb.size <= 0) continue;
            if (fixed && !fixed->reads_constant_range(cb.slot, 0, UINT32_MAX, paired_vs)) continue;
            const uint16_t cb_idx = uint16_t(plan.cbs.size());
            Material::PassDrawPlan::StageCB out;
            out.stage = stage;
            out.slot = cb.slot;
            out.bytes.assign(size_t(cb.size), 0);
            uint8_t* dst = out.bytes.data();
            const size_t sz = out.bytes.size();

            for (const CBParam& cp : cb.params) {
                if (cp.offset < 0 || size_t(cp.offset) >= sz) continue;
                if (fixed && !fixed->reads_constant_range(cb.slot, cp.offset, param_bytes(cp), paired_vs)) continue;
                if (lit && cp.light_kind) {
                    lay.per_light_patches.push_back({cb_idx, &cp});
                    continue;
                }
                const uint8_t bk = cp.builtin_kind;
                if (bk != Builtins::None) {
                    if (bk == Builtins::ColorSpaceDouble) {
                        const float two[4] = {2.0f, 2.0f, 2.0f, 2.0f};
                        write_fast_vec(cp, two, dst, sz);
                    } else if (bk == Builtins::ProbesOcclusion) {
                        const float one[4] = {1.0f, 1.0f, 1.0f, 1.0f};
                        write_fast_vec(cp, one, dst, sz);
                    } else if (bk == Builtins::ObjectToWorld || bk == Builtins::WorldToObject ||
                               bk == Builtins::MatrixMVP || bk == Builtins::MatrixMV ||
                               bk == Builtins::WorldTransformParams) {
                        lay.draw_reads_camera |= bk == Builtins::MatrixMVP || bk == Builtins::MatrixMV;
                        lay.draw_reads_inverse |= bk == Builtins::WorldToObject;
                        lay.per_draw_env_patches.push_back({cb_idx, &cp});
                        out.has_per_draw_patch = true;
                    } else if (bk == Builtins::Time || bk == Builtins::SinTime || bk == Builtins::CosTime ||
                               bk == Builtins::DeltaTime) {
                        lay.per_time_env_patches.push_back({cb_idx, &cp});
                    } else if (is_ambient_builtin(bk)) {
                        lay.per_ambient_patches.push_back({cb_idx, &cp});
                    } else {
                        lay.per_cam_env_patches.push_back({cb_idx, &cp});
                        if (bk == Builtins::CameraPos) {
                            lay.reads_cam_pos = true;
                        } else if (bk == Builtins::ProjectionParams || bk == Builtins::ZBufferParams ||
                                   bk == Builtins::OrthoParams) {
                            lay.reads_cam_clip_params = true;
                        }
                    }
                    continue;
                }
                rec_read_prop(cp.prop);
                lay.param_index.push_back({cp.prop, cb_idx, Derived::None, &cp});
                if ((plain_sprite && sids.is_override(cp.prop)) || (plain_particle && is_particle_override(cp.prop))) {
                    if (plain_sprite && cp.prop == sids.enable_ext_alpha) {
                        const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                        write_fast_vec(cp, zero, dst, sz);
                    } else if (cp.prop == sids.renderer_color || cp.prop == sids.flip) {
                        const float one[4] = {1.0f, 1.0f, 1.0f, 1.0f};
                        write_fast_vec(cp, one, dst, sz);
                    }
                    continue;
                }
                const size_t mat_idx = mprops.find_index(cp.prop);
                if (mat_idx != SIZE_MAX) {
                    const PropValue& pv = mall[mat_idx].second;
                    if (pv.type() != PropValue::Type::Texture) {
                        write_prop_value_fast(cp, pv, dst, sz);
                        lay.mat_patches.push_back({cb_idx, uint32_t(mat_idx), &cp});
                    }
                    continue;
                }
                const uint8_t dk = cp.derived_kind;
                if (dk == Derived::None) {
                    const uint16_t d = plan_add_global_dep(plan, cp.prop);
                    if (const PropValue* gv = gprops.find(cp.prop)) {
                        if (gv->type() != PropValue::Type::Texture) write_prop_value_fast(cp, *gv, dst, sz);
                    }
                    lay.global_patches.push_back({cb_idx, d, -1, Material::PassDrawPlan::GlobalPatch::Direct, &cp});
                    continue;
                }
                const bool base_is_sprite_ovr =
                    (plain_sprite && sids.is_override(cp.derived_base)) ||
                    (plain_particle && is_particle_override(cp.derived_base));
                const size_t base_mat_idx = base_is_sprite_ovr ? SIZE_MAX : mprops.find_index(cp.derived_base);
                const bool base_is_local = base_is_sprite_ovr || (base_mat_idx != SIZE_MAX);
                const bool rebuild_on_ovr_presence = (dk == Derived::TexelSize) || base_is_local;
                const uint16_t ovr_d = plan_add_global_dep(plan, cp.prop, false, rebuild_on_ovr_presence);
                if (const PropValue* gv = gprops.find(cp.prop)) {
                    if (gv->type() != PropValue::Type::Texture) write_prop_value_fast(cp, *gv, dst, sz);
                    lay.global_patches.push_back({cb_idx, ovr_d, -1, Material::PassDrawPlan::GlobalPatch::Direct, &cp});
                    continue;
                }
                rec_read_prop(cp.derived_base);
                lay.param_index.push_back({cp.derived_base, cb_idx, dk, &cp});
                if (base_is_sprite_ovr) {
                    if (cp.derived_base == sids.main_tex) {
                        if (dk == Derived::ST || dk == Derived::HDR) {
                            const float st[4] = {1.0f, 1.0f, 0.0f, 0.0f};
                            write_fast_vec(cp, st, dst, sz);
                        } else if (dk == Derived::TexelSize) {
                            plan.texel_patches.push_back({cb_idx, -1, cp.derived_base, true, -1, -1, &cp});
                        }
                    } else {
                        // Non-texture sprite overrides (_EnableExternalAlpha, _RendererColor, _Flip) shadow
                        // any material/global texture under that name, yielding default ST/HDR and 4x4 texel size.
                        if (dk == Derived::TexelSize) {
                            const float ts[4] = {0.25f, 0.25f, 4.0f, 4.0f};
                            write_fast_vec(cp, ts, dst, sz);
                        } else {
                            const float st[4] = {1.0f, 1.0f, 0.0f, 0.0f};
                            write_fast_vec(cp, st, dst, sz);
                        }
                    }
                } else if (base_mat_idx != SIZE_MAX) {
                    if (dk == Derived::ST) {
                        float st[4];
                        mall[base_mat_idx].second.copy_st(st);
                        write_fast_vec(cp, st, dst, sz);
                        lay.mat_st_patches.push_back({cb_idx, uint32_t(base_mat_idx), &cp});
                    } else if (dk == Derived::TexelSize) {
                        plan.texel_patches.push_back({cb_idx, int32_t(base_mat_idx), cp.derived_base, false, -1, -1, &cp});
                    } else {
                        const float hdr[4] = {1.0f, 1.0f, 0.0f, 0.0f};
                        write_fast_vec(cp, hdr, dst, sz);
                    }
                } else {
                    if (dk == Derived::ST) {
                        const uint16_t base_d = plan_add_global_dep(plan, cp.derived_base, /*needs_st=*/true);
                        float st[4] = {1.0f, 1.0f, 0.0f, 0.0f};
                        if (const PropValue* bg = gprops.find(cp.derived_base)) bg->copy_st(st);
                        write_fast_vec(cp, st, dst, sz);
                        lay.global_patches.push_back(
                            {cb_idx, base_d, int16_t(ovr_d), Material::PassDrawPlan::GlobalPatch::DerivedST, &cp});
                    } else if (dk == Derived::TexelSize) {
                        plan.texel_patches.push_back({cb_idx, -1, cp.derived_base, false, -1, -1, &cp});
                    } else {
                        const uint16_t base_d = plan_add_global_dep(plan, cp.derived_base);
                        const float hdr[4] = {1.0f, 1.0f, 0.0f, 0.0f};
                        write_fast_vec(cp, hdr, dst, sz);
                        lay.global_patches.push_back(
                            {cb_idx, base_d, int16_t(ovr_d), Material::PassDrawPlan::GlobalPatch::DerivedHDR, &cp});
                    }
                }
            }
            out.version = next_cb_version();
            plan.cbs.push_back(std::move(out));
        }

        for (const TexBinding& tb : v.textures) {
            if (stage_prog && !stage_prog->reads_texture_slot(tb.slot)) continue;
            if (lit && is_light_texture(tb.prop)) {
                const auto k = Material::PassDrawPlan::TexPlan::LightTexture;
                plan.textures.push_back({k, stage, tb.slot, tb.sampler_slot, -1, tb.prop, nullptr});
                continue;
            }
            rec_read_prop(tb.prop);
            if ((plain_sprite && sids.is_override(tb.prop)) || (plain_particle && is_particle_override(tb.prop))) {
                const auto kind = (override_main_tex && tb.prop == sids.main_tex)
                                      ? Material::PassDrawPlan::TexPlan::SpriteMain
                                      : Material::PassDrawPlan::TexPlan::DefaultOnly;
                plan.textures.push_back({kind, stage, tb.slot, tb.sampler_slot, -1, tb.prop, nullptr});
                continue;
            }
            const size_t mat_idx = mprops.find_index(tb.prop);
            if (mat_idx != SIZE_MAX) {
                plan.textures.push_back({Material::PassDrawPlan::TexPlan::MatProp, stage, tb.slot, tb.sampler_slot,
                                         int32_t(mat_idx), tb.prop, nullptr});
                continue;
            }
            plan.textures.push_back({Material::PassDrawPlan::TexPlan::Global, stage, tb.slot, tb.sampler_slot, -1,
                                     tb.prop, nullptr});
        }

        for (const InlineSampler& is : v.samplers) {
            lay.inline_samplers.push_back({stage, is.slot, decode_inline_sampler(is.flags)});
        }
    };

    add_stage(gfx::Stage::Vertex, vs);
    lay.vs_cb_count = uint16_t(plan.cbs.size());
    lay.vs_texel_count = uint16_t(plan.texel_patches.size());
    lay.vs_tex_count = uint16_t(plan.textures.size());
    lay.vs_smp_count = uint16_t(lay.inline_samplers.size());
    add_stage(gfx::Stage::Fragment, ps);

    auto rec_state_prop = [&](const StateValue& sv) {
        if (sv.prop < 0) return;
        rec_read_prop(sv.prop);
        lay.state_props.push_back(sv.prop);
        if (plain_sprite && sids.is_override(sv.prop)) return;
        const size_t idx = mprops.find_index(sv.prop);
        if (idx != SIZE_MAX) {
            for (const auto& existing : plan.mat_state_deps) {
                if (existing.prop_idx == uint32_t(idx)) return;
            }
            plan.mat_state_deps.push_back({uint32_t(idx), mall[idx].second.as_float()});
            return;
        }
        const uint16_t gd = plan_add_global_dep(plan, sv.prop);
        for (const auto& existing : plan.global_state_deps) {
            if (existing.dep_idx == gd) return;
        }
        const auto& dep = plan.global_deps[gd];
        const float cur = dep.present ? gprops.all()[size_t(dep.gidx)].second.as_float() : 0.0f;
        plan.global_state_deps.push_back({gd, dep.present, cur});
    };
    for_each_pass_state_value(pass.state, rec_state_prop);

    std::sort(lay.read_props.begin(), lay.read_props.end());
    lay.read_props.erase(std::unique(lay.read_props.begin(), lay.read_props.end()), lay.read_props.end());
    std::sort(lay.state_props.begin(), lay.state_props.end());
    lay.state_props.erase(std::unique(lay.state_props.begin(), lay.state_props.end()), lay.state_props.end());
    std::sort(lay.param_index.begin(), lay.param_index.end(),
              [](const Material::PassDrawPlan::ParamEntry& a, const Material::PassDrawPlan::ParamEntry& b) {
                  if (a.prop != b.prop) return a.prop < b.prop;
                  if (a.cb_idx != b.cb_idx) return a.cb_idx < b.cb_idx;
                  return a.derived_kind < b.derived_kind;
              });

    uint64_t gbloom = 0;
    for (const auto& dep : plan.global_deps) gbloom |= PropertySheet::prop_bloom_bit(dep.prop);
    lay.global_dep_bloom = gbloom;

    plan.layout = std::move(lo);
    plan.refresh_borrowed_cbs();
    plan.base_state = resolve_state(pass.state, state_props, false);
    plan.mat_layout_ver = mprops.layout_version();
    plan.mat_props_ver = mprops.value_version();
    plan.global_layout_ver = gprops.layout_version();
    plan.global_props_ver = gprops.value_version();
}

// Updates only `lay.per_draw_env_patches` on an already-validated PassDrawPlan.
// Skips redundant 64-byte matrix memcmp once `!same_world` is known, while preserving no-op
// version suppression for `WorldTransformParams` (which depends only on determinant sign).
inline void update_plan_per_draw_env(Material::PassDrawPlan& plan, const CamEnv& cam, const Matrix4& world,
                                     bool world_is_identity, DrawPlanKind kind, DrawMatrixScratch* scratch) {
    const Material::PassDrawPlan::Layout& lay = *plan.layout;
    if (lay.per_draw_env_patches.empty()) return;
    const uint32_t cur_tepoch =
        (scratch && scratch->tcache && scratch->world_idx != detail::TransformWorldCache::kInvalid)
            ? scratch->tcache->tcache_epoch
            : 0u;
    const uint32_t cur_wver = cur_tepoch ? scratch->tcache->world_ver_at(scratch->world_idx) : 0u;
    const bool direct_world = (kind == DrawPlanKind::Direct || kind == DrawPlanKind::PlainSprite) && !cur_wver &&
                              !world_is_identity && (lay.draw_reads_camera || lay.draw_reads_inverse);
    const bool same_world =
        (!lay.draw_reads_camera || plan.last_draw_cam_ver == cam.gl_ver) &&
        ((direct_world && plan.has_direct_world &&
          std::memcmp(plan.last_direct_world.m, world.m, sizeof world.m) == 0) ||
         (world_is_identity && plan.last_world_identity) ||
         (cur_wver != 0u && cur_wver == plan.last_world_ver && cur_tepoch == plan.last_world_tcache_epoch));
    if (same_world) return;
    uint32_t touched = 0;
    for (const auto& ep : lay.per_draw_env_patches) {
        auto& cb = plan.cbs[ep.cb_idx];
        const uint8_t bk = ep.cp->builtin_kind;
        if (bk == Builtins::WorldTransformParams) {
            bool changed = false;
            write_builtin_param(bk, *ep.cp, world, cam, cb.bytes.data(), cb.bytes.size(), world_is_identity, scratch,
                                nullptr, &changed);
            if (changed) {
                if (ep.cb_idx < 32) touched |= (1u << ep.cb_idx);
                else plan.bump_cb(ep.cb_idx, next_cb_version());
            }
        } else {
            write_builtin_param(bk, *ep.cp, world, cam, cb.bytes.data(), cb.bytes.size(), world_is_identity, scratch,
                                nullptr, nullptr);
            if (ep.cb_idx < 32) touched |= (1u << ep.cb_idx);
            else plan.bump_cb(ep.cb_idx, next_cb_version());
        }
    }
    while (touched) {
        const uint32_t bit = uint32_t(__builtin_ctz(touched));
        touched &= touched - 1u;
        plan.bump_cb(bit, next_cb_version());
    }
    plan.has_direct_world = direct_world;
    if (direct_world) plan.last_direct_world = world;
    plan.last_world_identity = world_is_identity;
    plan.last_world_tcache_epoch = cur_tepoch;
    plan.last_world_ver = cur_wver;
    plan.last_draw_cam_ver = cam.gl_ver;
}

Material::PassDrawPlan& ensure_and_update_pass_draw_plan(Material* material, const ShaderData& sd,
                                                         const ShaderPass& pass, Material::PassCache& pc,
                                                         DrawPlanKind kind, const Matrix4& world,
                                                         bool world_is_identity, const CamEnv*& out_cam,
                                                         DrawMatrixScratch* scratch = nullptr,
                                                         const CamEnv* known_cam = nullptr) {
    const bool plain_sprite = (kind == DrawPlanKind::PlainSprite);
    auto& plan_ptr = (kind == DrawPlanKind::PlainSprite)        ? pc.plan_sprite
                     : (kind == DrawPlanKind::PlainParticle)    ? pc.plan_particle
                     : (kind == DrawPlanKind::PlainParticleTex) ? pc.plan_particle_tex
                                                                : pc.plan_direct;
    const uint64_t mat_lver = material->props.layout_version();
    bool need_build = !plan_ptr || !plan_ptr->layout || plan_ptr->mat_layout_ver != mat_lver;
    if (!need_build && plan_ptr->global_props_ver != global_properties().value_version()) {
        if (!update_plan_globals(*plan_ptr, material, sd, pass, plain_sprite)) {
            need_build = true;
        }
    }
    if (need_build) {
        if (!plan_ptr) plan_ptr.reset(new Material::PassDrawPlan());
        build_pass_draw_plan(*plan_ptr, material, sd, pass, *pc.vs, *pc.ps, pc.programs, kind, pc.lit);
    }

    Material::PassDrawPlan& plan = *plan_ptr;
    const Material::PassDrawPlan::Layout& lay = *plan.layout;
    auto bump_touched = [&](uint32_t mask) {
        while (mask) {
            const uint32_t bit = uint32_t(__builtin_ctz(mask));
            mask &= mask - 1u;
            plan.bump_cb(bit, next_cb_version());
        }
    };

    const uint64_t mat_pver = material->props.value_version();
    if (plan.mat_props_ver != mat_pver) {
        const auto& mall = material->props.all();
        uint32_t touched = 0;
        for (const auto& mp : lay.mat_patches) {
            auto& cb = plan.cbs[mp.cb_idx];
            write_prop_value_fast(*mp.cp, mall[mp.prop_idx].second, cb.bytes.data(), cb.bytes.size());
            if (mp.cb_idx < 32) touched |= (1u << mp.cb_idx);
            else plan.bump_cb(mp.cb_idx, next_cb_version());
        }
        for (const auto& stp : lay.mat_st_patches) {
            auto& cb = plan.cbs[stp.cb_idx];
            float st[4];
            mall[stp.prop_idx].second.copy_st(st);
            write_fast_vec(*stp.cp, st, cb.bytes.data(), cb.bytes.size());
            if (stp.cb_idx < 32) touched |= (1u << stp.cb_idx);
            else plan.bump_cb(stp.cb_idx, next_cb_version());
        }
        if (touched) bump_touched(touched);
        if (!plan.mat_state_deps.empty()) {
            bool state_changed = false;
            for (auto& sd_dep : plan.mat_state_deps) {
                const float cur = mall[sd_dep.prop_idx].second.as_float();
                if (std::memcmp(&cur, &sd_dep.value, sizeof(float)) != 0) {
                    sd_dep.value = cur;
                    state_changed = true;
                }
            }
            if (state_changed) {
                const Props state_props{plain_sprite ? &plain_sprite_ids().state_sheet : nullptr, &material->props,
                                        &sd, nullptr};
                plan.base_state = resolve_state(pass.state, state_props, false);
            }
        }
        plan.mat_props_ver = mat_pver;
    }

    const CamEnv& cam = known_cam ? *known_cam : current_cam_env();
    out_cam = &cam;
    if (!lay.per_cam_env_patches.empty()) {
        bool cam_dirty = (plan.last_cam_ver != cam.gl_ver);
        if (!cam_dirty && lay.reads_cam_pos && plan.last_cam_pos_ver != cam.camera_pos_ver) {
            cam_dirty = true;
        }
        if (!cam_dirty && lay.reads_cam_clip_params) {
            const float cn = cam.camera ? cam.camera->near_clip : 0.3f;
            const float cf = cam.camera ? cam.camera->far_clip : 1000.0f;
            const float co = cam.camera ? cam.camera->orthographic_size : 1.0f;
            const bool cor = cam.camera ? cam.camera->orthographic : false;
            if (plan.last_cam_near != cn || plan.last_cam_far != cf || plan.last_cam_ortho_size != co ||
                plan.last_cam_ortho != cor) {
                cam_dirty = true;
            }
        }
        if (cam_dirty) {
            uint32_t touched = 0;
            for (const auto& ep : lay.per_cam_env_patches) {
                auto& cb = plan.cbs[ep.cb_idx];
                bool changed = false;
                write_builtin_param(ep.cp->builtin_kind, *ep.cp, world, cam, cb.bytes.data(), cb.bytes.size(),
                                    false, nullptr, nullptr, &changed);
                if (changed) {
                    if (ep.cb_idx < 32) touched |= (1u << ep.cb_idx);
                    else plan.bump_cb(ep.cb_idx, next_cb_version());
                }
            }
            if (touched) bump_touched(touched);
            plan.last_cam_ver = cam.gl_ver;
            if (lay.reads_cam_pos) plan.last_cam_pos_ver = cam.camera_pos_ver;
            if (lay.reads_cam_clip_params) {
                plan.last_cam_near = cam.camera ? cam.camera->near_clip : 0.3f;
                plan.last_cam_far = cam.camera ? cam.camera->far_clip : 1000.0f;
                plan.last_cam_ortho_size = cam.camera ? cam.camera->orthographic_size : 1.0f;
                plan.last_cam_ortho = cam.camera ? cam.camera->orthographic : false;
            }
        }
    }

    if (!lay.per_time_env_patches.empty()) {
        const float t = shader_time();
        const float dt = player::state.delta_time;
        uint32_t tb = 0, dtb = 0;
        std::memcpy(&tb, &t, 4);
        std::memcpy(&dtb, &dt, 4);
        if (!plan.has_time_stamp || plan.last_time_bits != tb || plan.last_dt_bits != dtb) {
            uint32_t touched = 0;
            for (const auto& ep : lay.per_time_env_patches) {
                auto& cb = plan.cbs[ep.cb_idx];
                bool changed = false;
                write_builtin_param(ep.cp->builtin_kind, *ep.cp, world, cam, cb.bytes.data(), cb.bytes.size(),
                                    false, nullptr, nullptr, &changed);
                if (changed) {
                    if (ep.cb_idx < 32) touched |= (1u << ep.cb_idx);
                    else plan.bump_cb(ep.cb_idx, next_cb_version());
                }
            }
            if (touched) bump_touched(touched);
            plan.has_time_stamp = true;
            plan.last_time_bits = tb;
            plan.last_dt_bits = dtb;
        }
    }

    update_plan_per_draw_env(plan, cam, world, world_is_identity, kind, scratch);

    if (!lay.per_ambient_patches.empty()) {
        const FrameAmbient& fa = frame_ambient();
        if (plan.last_ambient_ver != fa.version) {
            uint32_t touched = 0;
            for (const auto& ep : lay.per_ambient_patches) {
                auto& cb = plan.cbs[ep.cb_idx];
                if (write_ambient_builtin(ep.cp->builtin_kind, *ep.cp, fa, cb.bytes.data(), cb.bytes.size())) {
                    if (ep.cb_idx < 32) touched |= (1u << ep.cb_idx);
                    else plan.bump_cb(ep.cb_idx, next_cb_version());
                }
            }
            if (touched) bump_touched(touched);
            plan.last_ambient_ver = fa.version;
        }
    }

    if (!lay.per_light_patches.empty()) {
        const LightBlock& lb = g_lit_block ? *g_lit_block : kNoLights;
        if (plan.last_light_ver != lb.version) {
            uint32_t touched = 0;
            for (const auto& ep : lay.per_light_patches) {
                auto& cb = plan.cbs[ep.cb_idx];
                if (write_light_param(ep.cp->light_kind, *ep.cp, lb, cb.bytes.data(), cb.bytes.size())) {
                    if (ep.cb_idx < 32) touched |= (1u << ep.cb_idx);
                    else plan.bump_cb(ep.cb_idx, next_cb_version());
                }
            }
            if (touched) bump_touched(touched);
            plan.last_light_ver = lb.version;
        }
    }
    return plan;
}

// A lit plan's _LightTexture0 / _LightTextureB0, from the light block being drawn.
inline void resolve_plan_light_texture(const ShaderData& sd, Material::PassDrawPlan::TexPlan& tp,
                                       const PairPrograms& programs, gfx::Program* replay_ps,
                                       gfx::Texture*& out_g, gfx::Sampler& out_sampler) {
    const LightBlock& lb = g_lit_block ? *g_lit_block : kNoLights;
    const auto* program = tp.stage == gfx::Stage::Vertex ? programs.vs : (replay_ps ? replay_ps : programs.ps);
    gfx::Texture* g = nullptr;
    gfx::Sampler sampler;
    light_texture(tp.prop, lb, program, tp.slot, g, sampler);
    if (!g) {
        if (!tp.default_gpu) tp.default_gpu = default_for(&sd, tp.prop);
        g = tp.default_gpu;
    }
    out_g = g;
    out_sampler = sampler;
}

void bind_plan_light_texture(gfx::Device* dev, const ShaderData& sd, Material::PassDrawPlan::TexPlan& tp,
                             const PairPrograms& programs, gfx::Program* replay_ps = nullptr) {
    gfx::Texture* g = nullptr;
    gfx::Sampler sampler;
    resolve_plan_light_texture(sd, tp, programs, replay_ps, g, sampler);
    dev->set_texture_and_sampler(tp.stage, tp.slot, g, tp.sampler_slot, sampler);
}

inline void zero_param_registers(const CBParam& cp, uint8_t* buf, size_t size) {
    if (cp.offset < 0 || size_t(cp.offset) >= size) return;
    int regs = 1, width = 1;
    param_shape(cp, regs, width);
    const size_t max_elems = size_t(std::max(1, cp.array_size));
    uint8_t* dst = buf + cp.offset;
    const size_t room = size - size_t(cp.offset);
    const uint32_t zero = 0;
    for (size_t e = 0; e < max_elems; ++e) {
        for (int k = 0; k < regs; ++k) {
            for (int j = 0; j < width; ++j) {
                const size_t at = ((e * size_t(regs) + size_t(k)) * 4 + size_t(j)) * 4;
                if (at + 4 > room) return;
                std::memcpy(dst + at, &zero, 4);
            }
        }
    }
}

// Fast cached resolution for steady-state PassDrawPlan::TexPlan (MatProp / Global / DefaultOnly).
// Eliminates per-draw virtual Texture::gpu(), Texture::sampler(), and is_destroyed() calls when
// the material/global PropertySheet texture_version() and texture_state_generation() are unchanged.
inline void resolve_cached_tex_plan(Material::PassDrawPlan::TexPlan& tp, const ShaderData& sd,
                                    const std::vector<std::pair<int32_t, PropValue>>& mall, uint64_t mat_tex_ver,
                                    uint64_t global_tex_ver, uint64_t cur_tex_gen, uint64_t cur_gy_epoch,
                                    uint32_t touch_stamp, Texture* sprite_main_tex, gfx::Texture*& out_g,
                                    gfx::Sampler& out_smp) {
    if (tp.kind == Material::PassDrawPlan::TexPlan::MatProp || tp.kind == Material::PassDrawPlan::TexPlan::Global ||
        tp.kind == Material::PassDrawPlan::TexPlan::DefaultOnly) {
        const uint64_t cur_pver =
            tp.kind == Material::PassDrawPlan::TexPlan::MatProp
                ? mat_tex_ver
                : (tp.kind == Material::PassDrawPlan::TexPlan::Global ? global_tex_ver : 0ull);
        if (tp.cached_valid && tp.cached_props_ver == cur_pver) {
            Texture* ct = tp.cached_tex;
            if (!ct) {
                // Default/null textures resolve to immutable tp.default_gpu + default Sampler regardless of
                // unrelated texture_state_generation() bumps (e.g. temporary RenderTexture creation/release).
                out_g = tp.cached_gpu;
                out_smp = tp.cached_sampler;
                return;
            }
            const bool gen_same = (tp.cached_tex_gen == cur_tex_gen);
            if (tp.cached_graveyard_epoch == cur_gy_epoch && (gen_same || !ct->is_destroyed())) {
                if (ct->class_id == ClassID::Texture2D) {
                    auto* t2d = static_cast<Texture2D*>(ct);
                    if (!t2d->dirty && !t2d->cold_evicted && t2d->pack_source < 0 && t2d->tex.get() == tp.cached_gpu) {
                        if (!gen_same) {
                            tp.cached_sampler = t2d->sampler();
                            tp.cached_tex_gen = cur_tex_gen;
                        }
                        if (tp.cached_touch_frame != touch_stamp) {
                            if (t2d->last_used_frame != touch_stamp) t2d->last_used_frame = touch_stamp;
                            tp.cached_touch_frame = touch_stamp;
                        }
                        out_g = tp.cached_gpu;
                        out_smp = tp.cached_sampler;
                        return;
                    }
                } else if (ct->class_id == ClassID::Cubemap && tp.cached_gpu) {
                    if (!gen_same) {
                        tp.cached_sampler = ct->sampler();
                        tp.cached_tex_gen = cur_tex_gen;
                    }
                    out_g = tp.cached_gpu;
                    out_smp = tp.cached_sampler;
                    return;
                }
            }
        }
        Texture* t = nullptr;
        if (tp.kind == Material::PassDrawPlan::TexPlan::MatProp) {
            Texture* bt = mall[size_t(tp.mat_idx)].second.texture();
            t = (bt && !bt->is_destroyed()) ? bt : nullptr;
        } else if (tp.kind == Material::PassDrawPlan::TexPlan::Global) {
            const PropertySheet& gp = global_properties();
            const uint64_t glv = gp.layout_version();
            if (tp.global_layout_ver != glv) {
                const size_t gi = gp.find_index(tp.prop);
                tp.global_idx = (gi != SIZE_MAX) ? int32_t(gi) : -1;
                tp.global_layout_ver = glv;
            }
            if (tp.global_idx >= 0) {
                Texture* bt = gp.all()[size_t(tp.global_idx)].second.texture();
                t = (bt && !bt->is_destroyed()) ? bt : nullptr;
            }
        }
        gfx::Texture* g = t ? t->gpu() : nullptr;
        if (!g) {
            if (!tp.default_gpu) tp.default_gpu = default_for(&sd, tp.prop);
            g = tp.default_gpu;
        }
        const gfx::Sampler smp = t ? t->sampler() : gfx::Sampler();
        out_g = g;
        out_smp = smp;
        // Cache resolved result for null, uploaded Texture2D, or uploaded Cubemap (re-read texture_state_generation()
        // because t->gpu() may have performed a first-time upload and bumped it).
        if (!t || (t->class_id == ClassID::Texture2D && static_cast<Texture2D*>(t)->tex.get() == g) ||
            (t->class_id == ClassID::Cubemap && g)) {
            tp.cached_tex = t;
            tp.cached_gpu = g;
            tp.cached_sampler = smp;
            tp.cached_props_ver = cur_pver;
            tp.cached_tex_gen = texture_asset_state_generation();
            tp.cached_graveyard_epoch = texture_asset_retire_epoch();
            tp.cached_touch_frame = touch_stamp;
            tp.cached_valid = true;
        } else {
            tp.cached_valid = false;
        }
        return;
    }
    if (tp.kind == Material::PassDrawPlan::TexPlan::SpriteMain) {
        if (!sprite_main_tex) {
            if (tp.cached_valid && tp.cached_tex == nullptr) {
                out_g = tp.cached_gpu;
                out_smp = tp.cached_sampler;
                return;
            }
            if (!tp.default_gpu) tp.default_gpu = default_for(&sd, tp.prop);
            out_g = tp.default_gpu;
            out_smp = gfx::Sampler();
            tp.cached_tex = nullptr;
            tp.cached_gpu = out_g;
            tp.cached_sampler = out_smp;
            tp.cached_tex_gen = cur_tex_gen;
            tp.cached_graveyard_epoch = cur_gy_epoch;
            tp.cached_touch_frame = touch_stamp;
            tp.cached_valid = true;
            return;
        }
        // Single-slot last-texture cache hit (avoids virtual gpu() and sampler() on repeated draws).
        if (tp.cached_valid && tp.cached_tex == sprite_main_tex && tp.cached_graveyard_epoch == cur_gy_epoch) {
            const bool gen_same = (tp.cached_tex_gen == cur_tex_gen);
            if (!sprite_main_tex->is_destroyed()) {
                if (sprite_main_tex->class_id == ClassID::Texture2D) {
                    auto* t2d = static_cast<Texture2D*>(sprite_main_tex);
                    if (!t2d->dirty && !t2d->cold_evicted && t2d->pack_source < 0 &&
                        (!t2d->source || t2d->source_loaded) && tp.cached_gpu && t2d->tex.get() == tp.cached_gpu) {
                        if (!gen_same) {
                            tp.cached_sampler = t2d->sampler();
                            tp.cached_tex_gen = cur_tex_gen;
                        }
                        if (tp.cached_touch_frame != touch_stamp) {
                            if (t2d->last_used_frame != touch_stamp) t2d->last_used_frame = touch_stamp;
                            tp.cached_touch_frame = touch_stamp;
                        }
                        out_g = tp.cached_gpu;
                        out_smp = tp.cached_sampler;
                        return;
                    }
                } else if (sprite_main_tex->class_id == ClassID::Cubemap && tp.cached_gpu) {
                    if (!gen_same) {
                        tp.cached_sampler = sprite_main_tex->sampler();
                        tp.cached_tex_gen = cur_tex_gen;
                    }
                    out_g = tp.cached_gpu;
                    out_smp = tp.cached_sampler;
                    return;
                }
            }
        }
        // Cache miss (atlas switch, first draw, sampler/state change, or non-Texture2D/destroyed).
        Texture* t = !sprite_main_tex->is_destroyed() ? sprite_main_tex : nullptr;
        gfx::Texture* g = nullptr;
        bool inline_t2d_hit = false;
        if (t && t->class_id == ClassID::Texture2D) {
            auto* t2d = static_cast<Texture2D*>(t);
            if (!t2d->dirty && !t2d->cold_evicted && t2d->pack_source < 0 &&
                (!t2d->source || t2d->source_loaded)) {
                g = t2d->tex.get();
                if (g) {
                    if (t2d->last_used_frame != touch_stamp) t2d->last_used_frame = touch_stamp;
                    inline_t2d_hit = true;
                }
            }
        }
        if (!inline_t2d_hit) {
            g = t ? t->gpu() : nullptr;
        }
        if (!g) {
            if (!tp.default_gpu) tp.default_gpu = default_for(&sd, tp.prop);
            g = tp.default_gpu;
        }
        const gfx::Sampler smp = t ? t->sampler() : gfx::Sampler();
        out_g = g;
        out_smp = smp;
        if (!t || (t->class_id == ClassID::Texture2D && g && static_cast<Texture2D*>(t)->tex.get() == g) ||
            (t->class_id == ClassID::Cubemap && g)) {
            tp.cached_tex = t;
            tp.cached_gpu = g;
            tp.cached_sampler = smp;
            tp.cached_tex_gen = inline_t2d_hit ? cur_tex_gen : texture_asset_state_generation();
            tp.cached_graveyard_epoch = inline_t2d_hit ? cur_gy_epoch : texture_asset_retire_epoch();
            tp.cached_touch_frame = touch_stamp;
            tp.cached_valid = true;
        } else {
            tp.cached_valid = false;
        }
        return;
    }
    if (!tp.default_gpu) tp.default_gpu = default_for(&sd, tp.prop);
    out_g = tp.default_gpu;
    out_smp = gfx::Sampler();
}

bool submit_pass_draw_plan_body(gfx::Device* dev, Material* material, const ShaderData& sd, const Material::PassCache& pc,
                                Material::PassDrawPlan& plan, const CamEnv& cam, bool neg_det, Texture* sprite_main_tex,
                                const gfx::DrawCall& call, const gfx::PipelineState* state = nullptr,
                                gfx::Program* replay_ps = nullptr, gfx::Program* replay_vs = nullptr,
                                const gfx::DrawIndexRange* ranges = nullptr, size_t range_count = 0) {
    const auto& lay = *plan.layout;
    const bool has_tex = !plan.textures.empty();
    auto bind_tex_range = [&](size_t tex_lo, size_t tex_hi, const std::vector<std::pair<int32_t, PropValue>>& mall,
                              uint64_t mat_tex_ver, uint64_t global_tex_ver, uint64_t cur_tex_gen,
                              uint64_t cur_gy_epoch, uint32_t touch_stamp) {
        if (tex_lo >= tex_hi) return;
        gfx::Device::BoundTexture tbatch[16];
        size_t nb = 0;
        for (size_t i = tex_lo; i < tex_hi; ++i) {
            auto& tp = plan.textures[i];
            gfx::Texture* g = nullptr;
            gfx::Sampler smp{};
            if (tp.kind == Material::PassDrawPlan::TexPlan::LightTexture) {
                resolve_plan_light_texture(sd, tp, pc.programs, replay_ps, g, smp);
            } else {
                resolve_cached_tex_plan(tp, sd, mall, mat_tex_ver, global_tex_ver, cur_tex_gen, cur_gy_epoch,
                                        touch_stamp, sprite_main_tex, g, smp);
            }
            tbatch[nb++] = {g, smp, tp.stage, int16_t(tp.slot), int16_t(tp.sampler_slot)};
            if (nb == 16) {
                dev->set_textures_and_samplers_batch(tbatch, nb);
                nb = 0;
            }
        }
        if (nb > 0) dev->set_textures_and_samplers_batch(tbatch, nb);
    };
    if (plan.texel_patches.empty()) {
        if (!plan.borrowed_cbs.empty()) {
            dev->set_constants_borrowed_batch(plan.borrowed_cbs.data(), plan.borrowed_cbs.size());
        }
        if (has_tex) {
            const auto& mall = material->props.all();
            const uint64_t mat_tex_ver = material->props.texture_version();
            const uint64_t cur_tex_gen = texture_asset_state_generation();
            const uint64_t global_tex_ver = global_properties().texture_version();
            const uint64_t cur_gy_epoch = texture_asset_retire_epoch();
            const uint32_t touch_stamp = uint32_t(frame_number()) + 1u;
            bind_tex_range(0, plan.textures.size(), mall, mat_tex_ver, global_tex_ver, cur_tex_gen, cur_gy_epoch,
                           touch_stamp);
        }
        if (!lay.inline_samplers.empty()) {
            for (const auto& is : lay.inline_samplers) {
                dev->set_sampler(is.stage, is.slot, is.sampler);
            }
        }
    } else {
        const auto& mall = material->props.all();
        const uint64_t mat_tex_ver = material->props.texture_version();
        const uint64_t cur_tex_gen = has_tex ? texture_asset_state_generation() : 0ull;
        const uint64_t global_tex_ver = has_tex ? global_properties().texture_version() : 0ull;
        const uint64_t cur_gy_epoch = has_tex ? texture_asset_retire_epoch() : 0ull;
        const uint32_t touch_stamp = has_tex ? (uint32_t(frame_number()) + 1u) : 0u;
        auto bind_stage = [&](size_t cb_lo, size_t cb_hi, size_t txl_lo, size_t txl_hi, size_t tex_lo, size_t tex_hi,
                              size_t smp_lo, size_t smp_hi) {
            for (size_t i = txl_lo; i < txl_hi; ++i) {
                auto& tp = plan.texel_patches[i];
                Texture* t = nullptr;
                if (tp.is_sprite_main) {
                    t = (sprite_main_tex && !sprite_main_tex->is_destroyed()) ? sprite_main_tex : nullptr;
                } else if (tp.mat_idx >= 0) {
                    Texture* bt = mall[size_t(tp.mat_idx)].second.texture();
                    t = (bt && !bt->is_destroyed()) ? bt : nullptr;
                } else if (const PropValue* gv = global_properties().find(tp.base_prop)) {
                    Texture* bt = gv->texture();
                    t = (bt && !bt->is_destroyed()) ? bt : nullptr;
                }
                int iw = 4, ih = 4;
                if (t) t->sampled_size(iw, ih);
                if (tp.last_w != iw || tp.last_h != ih) {
                    const float w = float(iw), h = float(ih);
                    const float v[4] = {1.0f / w, 1.0f / h, w, h};
                    auto& cb = plan.cbs[tp.cb_idx];
                    write_fast_vec(*tp.cp, v, cb.bytes.data(), cb.bytes.size());
                    plan.bump_cb(tp.cb_idx, next_cb_version());
                    tp.last_w = iw;
                    tp.last_h = ih;
                }
            }
            if (cb_lo < cb_hi && cb_hi <= plan.borrowed_cbs.size()) {
                dev->set_constants_borrowed_batch(plan.borrowed_cbs.data() + cb_lo, cb_hi - cb_lo);
            }
            bind_tex_range(tex_lo, tex_hi, mall, mat_tex_ver, global_tex_ver, cur_tex_gen, cur_gy_epoch, touch_stamp);
            for (size_t i = smp_lo; i < smp_hi; ++i) {
                const auto& is = lay.inline_samplers[i];
                dev->set_sampler(is.stage, is.slot, is.sampler);
            }
        };
        bind_stage(0, lay.vs_cb_count, 0, lay.vs_texel_count, 0, lay.vs_tex_count, 0, lay.vs_smp_count);
        bind_stage(lay.vs_cb_count, plan.cbs.size(), lay.vs_texel_count, plan.texel_patches.size(), lay.vs_tex_count,
                   plan.textures.size(), lay.vs_smp_count, lay.inline_samplers.size());
    }

    static gfx::DrawCall geometry;
    geometry.vs = replay_vs ? replay_vs : pc.programs.vs;
    geometry.ps = replay_ps ? replay_ps : pc.programs.ps;
    geometry.state = state ? *state : plan.base_state;
    geometry.state.front_ccw = cam.into_texture ^ neg_det;
    if (g_light_scissor_active) geometry.state.scissor = true;
    if (g_stencil_override || g_reserved_stencil_bits) {
        apply_engine_stencil(geometry.state, g_stencil_override, g_reserved_stencil_bits);
    }
    geometry.attribs = call.attribs;
    geometry.attrib_count = call.attrib_count;
    geometry.present_semantics = call.present_semantics;
    const int sc = call.stream_count < 0 ? 0 : (call.stream_count > 16 ? 16 : call.stream_count);
    geometry.stream_count = sc;
    for (int i = 0; i < sc; ++i) geometry.streams[i] = call.streams[i];
    geometry.index_buffer = call.index_buffer;
    geometry.index32 = call.index32;
    geometry.topology = call.topology;
    geometry.index_count = call.index_count;
    geometry.instance_count = call.instance_count;
    geometry.first_index = call.first_index;
    geometry.base_vertex = call.base_vertex;
    geometry.uniform_buffers = call.uniform_buffers;
    if (call.vertex_source && !call.vertex_source->resolve(geometry.vs, geometry)) return false;
    if (ranges && range_count > 0) {
        return dev->draw_indexed_ranges(geometry, ranges, range_count);
    }
    return dev->draw_checked(geometry);
}

bool execute_pass_draw_plan_runs(gfx::Device* dev, Material* material, const ShaderData& sd, const ShaderPass& pass,
                                 Material::PassCache& pc, DrawPlanKind kind, Texture* sprite_main_tex,
                                 const Matrix4& world, const gfx::DrawCall& call, bool world_is_identity = false,
                                 DrawMatrixScratch* scratch = nullptr, const gfx::DrawIndexRange* ranges = nullptr,
                                 size_t range_count = 0, const CamEnv* known_cam = nullptr) {
    const CamEnv* cam_ptr = nullptr;
    std::optional<DrawMatrixScratch> local_scratch;
    DrawMatrixScratch* use_scratch = scratch ? scratch : &local_scratch.emplace();
    Material::PassDrawPlan& plan = ensure_and_update_pass_draw_plan(
        material, sd, pass, pc, kind, world, world_is_identity, cam_ptr, use_scratch, known_cam);
    const bool neg_det = world_has_neg_det(world, world_is_identity, use_scratch);
    return submit_pass_draw_plan_body(dev, material, sd, pc, plan, *cam_ptr, neg_det, sprite_main_tex, call, nullptr,
                                      nullptr, nullptr, ranges, range_count);
}

bool execute_pass_draw_plan(gfx::Device* dev, Material* material, const ShaderData& sd, const ShaderPass& pass,
                            Material::PassCache& pc, DrawPlanKind kind, Texture* sprite_main_tex, const Matrix4& world,
                            const gfx::DrawCall& call, bool world_is_identity = false) {
    return execute_pass_draw_plan_runs(dev, material, sd, pass, pc, kind, sprite_main_tex, world, call,
                                       world_is_identity, nullptr, nullptr, 0);
}

inline void apply_param_override_patch(uint8_t derived_kind, const CBParam& cp, const PropValue& pv, uint8_t* dst,
                                       size_t sz) {
    if (derived_kind == Derived::None) {
        if (pv.type() == PropValue::Type::Texture) {
            zero_param_registers(cp, dst, sz);
        } else {
            write_prop_value_fast(cp, pv, dst, sz);
        }
    } else if (derived_kind == Derived::ST) {
        float st[4] = {1.0f, 1.0f, 0.0f, 0.0f};
        pv.copy_st(st);
        write_fast_vec(cp, st, dst, sz);
    } else if (derived_kind == Derived::TexelSize) {
        Texture* bt = pv.texture();
        Texture* t = (bt && !bt->is_destroyed()) ? bt : nullptr;
        int iw = 4, ih = 4;
        if (t) t->sampled_size(iw, ih);
        const float w = float(iw), h = float(ih);
        const float v[4] = {1.0f / w, 1.0f / h, w, h};
        write_fast_vec(cp, v, dst, sz);
    } else {
        const float hdr[4] = {1.0f, 1.0f, 0.0f, 0.0f};
        write_fast_vec(cp, hdr, dst, sz);
    }
}

bool submit_pass_draw_plan_with_overrides(gfx::Device* dev, Material* material, const ShaderData& sd,
                                          const ShaderPass& pass, Material::PassCache& pc,
                                          Material::PassDrawPlan& plan, const CamEnv& cam, bool neg_det,
                                          const PropertySheet* override_props, const gfx::DrawCall& call,
                                          const gfx::PipelineState* state_override = nullptr,
                                          const gfx::DrawIndexRange* ranges = nullptr, size_t range_count = 0) {
    if (!override_props || override_props->all().empty()) {
        return submit_pass_draw_plan_body(dev, material, sd, pc, plan, cam, neg_det, nullptr, call, state_override,
                                          nullptr, nullptr, ranges, range_count);
    }

    struct ActiveOvr {
        int32_t prop = -1;
        const PropValue* pv = nullptr;
    };
    constexpr size_t kStackOvr = 16;
    ActiveOvr stack_ovrs[kStackOvr];
    static std::vector<ActiveOvr> heap_ovrs;
    ActiveOvr* ovrs = stack_ovrs;
    size_t ovr_count = 0;
    bool using_heap = false;
    bool any_state_ovr = false;
    for (const auto& kv : override_props->all()) {
        if (!plan.reads_prop(kv.first)) continue;
        const ActiveOvr o{kv.first, &kv.second};
        if (!using_heap) {
            if (ovr_count < kStackOvr) {
                stack_ovrs[ovr_count++] = o;
            } else {
                heap_ovrs.assign(stack_ovrs, stack_ovrs + ovr_count);
                heap_ovrs.push_back(o);
                ovrs = heap_ovrs.data();
                ovr_count = heap_ovrs.size();
                using_heap = true;
            }
        } else {
            heap_ovrs.push_back(o);
            ovrs = heap_ovrs.data();
            ovr_count = heap_ovrs.size();
        }
        if (plan.reads_state_prop(kv.first)) any_state_ovr = true;
    }

    if (ovr_count == 0) {
        return submit_pass_draw_plan_body(dev, material, sd, pc, plan, cam, neg_det, nullptr, call, state_override,
                                          nullptr, nullptr, ranges, range_count);
    }

    auto find_ovr = [&](int32_t pid) -> const ActiveOvr* {
        for (size_t i = 0; i < ovr_count; ++i)
            if (ovrs[i].prop == pid) return &ovrs[i];
        return nullptr;
    };

    struct PatchOp {
        uint16_t cb_idx;
        uint8_t derived_kind;
        const CBParam* cp;
        const ActiveOvr* ovr;
    };
    constexpr size_t kStackPatches = 32;
    PatchOp stack_patches[kStackPatches];
    static std::vector<PatchOp> heap_patches;
    PatchOp* patches = stack_patches;
    size_t patch_count = 0;
    bool patches_heap = false;
    uint64_t dirty_cb_mask = 0;
    const size_t n_cbs = plan.cbs.size();
    static std::vector<uint8_t> dirty_cb_big;
    if (n_cbs > 64) dirty_cb_big.assign(n_cbs, 0);
    auto mark_cb_dirty = [&](uint16_t ci) {
        if (ci < 64) dirty_cb_mask |= (uint64_t(1) << ci);
        else dirty_cb_big[ci] = 1;
    };
    auto is_cb_dirty = [&](size_t ci) -> bool {
        return ci < 64 ? ((dirty_cb_mask >> ci) & 1ull) != 0 : dirty_cb_big[ci] != 0;
    };

    const auto& pidx = plan.layout->param_index;
    for (size_t oi = 0; oi < ovr_count; ++oi) {
        const ActiveOvr& o = ovrs[oi];
        auto it = std::lower_bound(pidx.begin(), pidx.end(), o.prop,
                                   [](const Material::PassDrawPlan::ParamEntry& e, int32_t p) { return e.prop < p; });
        for (; it != pidx.end() && it->prop == o.prop; ++it) {
            if (it->derived_kind != Derived::None &&
                (find_ovr(it->cp->prop) != nullptr || global_properties().find(it->cp->prop) != nullptr))
                continue;
            mark_cb_dirty(it->cb_idx);
            const PatchOp op{it->cb_idx, it->derived_kind, it->cp, &o};
            if (!patches_heap) {
                if (patch_count < kStackPatches) {
                    stack_patches[patch_count++] = op;
                    continue;
                }
                heap_patches.assign(stack_patches, stack_patches + patch_count);
                patches_heap = true;
            }
            heap_patches.push_back(op);
            patches = heap_patches.data();
            patch_count = heap_patches.size();
        }
    }

    alignas(16) uint8_t stack_cb[4096];
    static std::vector<uint8_t> heap_cb;
    const auto& mall = material->props.all();
    const uint64_t mat_tex_ver = material->props.texture_version();
    const uint64_t cur_tex_gen = plan.textures.empty() ? 0ull : texture_asset_state_generation();
    const uint64_t global_tex_ver = plan.textures.empty() ? 0ull : global_properties().texture_version();
    const uint64_t cur_gy_epoch = plan.textures.empty() ? 0ull : texture_asset_retire_epoch();
    const uint32_t touch_stamp = plan.textures.empty() ? 0u : (uint32_t(frame_number()) + 1u);

    auto bind_stage = [&](size_t cb_lo, size_t cb_hi, size_t txl_lo, size_t txl_hi, size_t tex_lo, size_t tex_hi,
                          size_t smp_lo, size_t smp_hi) {
        for (size_t i = txl_lo; i < txl_hi; ++i) {
            auto& tp = plan.texel_patches[i];
            if (find_ovr(tp.base_prop) != nullptr || find_ovr(tp.cp->prop) != nullptr) continue;
            Texture* t = nullptr;
            if (tp.mat_idx >= 0) {
                Texture* bt = mall[size_t(tp.mat_idx)].second.texture();
                t = (bt && !bt->is_destroyed()) ? bt : nullptr;
            } else if (const PropValue* gv = global_properties().find(tp.base_prop)) {
                Texture* bt = gv->texture();
                t = (bt && !bt->is_destroyed()) ? bt : nullptr;
            }
            int iw = 4, ih = 4;
            if (t) t->sampled_size(iw, ih);
            if (tp.last_w != iw || tp.last_h != ih) {
                const float w = float(iw), h = float(ih);
                const float v[4] = {1.0f / w, 1.0f / h, w, h};
                auto& cb = plan.cbs[tp.cb_idx];
                write_fast_vec(*tp.cp, v, cb.bytes.data(), cb.bytes.size());
                plan.bump_cb(tp.cb_idx, next_cb_version());
                tp.last_w = iw;
                tp.last_h = ih;
            }
        }
        for (size_t i = cb_lo; i < cb_hi; ++i) {
            auto& cb = plan.cbs[i];
            if (!is_cb_dirty(i)) {
                dev->set_constants_borrowed(cb.stage, cb.slot, cb.bytes.data(), cb.bytes.size(), cb.version);
                continue;
            }
            const size_t sz = cb.bytes.size();
            uint8_t* dst = stack_cb;
            if (sz > sizeof(stack_cb)) {
                heap_cb.resize(sz);
                dst = heap_cb.data();
            }
            std::memcpy(dst, cb.bytes.data(), sz);
            for (size_t pi = 0; pi < patch_count; ++pi) {
                const PatchOp& op = patches[pi];
                if (op.cb_idx != i) continue;
                apply_param_override_patch(op.derived_kind, *op.cp, *op.ovr->pv, dst, sz);
            }
            bind_overridden_cb(dev, cb, dst, sz, plan.last_world_identity);
        }
        for (size_t i = tex_lo; i < tex_hi; ++i) {
            auto& tp = plan.textures[i];
            if (tp.kind == Material::PassDrawPlan::TexPlan::LightTexture) {
                bind_plan_light_texture(dev, sd, tp, pc.programs);
                continue;
            }
            gfx::Texture* g = nullptr;
            gfx::Sampler smp{};
            if (const ActiveOvr* o = find_ovr(tp.prop)) {
                Texture* bt = o->pv->texture();
                Texture* t = (bt && !bt->is_destroyed()) ? bt : nullptr;
                g = t ? t->gpu() : nullptr;
                if (!g) {
                    if (!tp.default_gpu) tp.default_gpu = default_for(&sd, tp.prop);
                    g = tp.default_gpu;
                }
                smp = t ? t->sampler() : gfx::Sampler();
            } else {
                resolve_cached_tex_plan(tp, sd, mall, mat_tex_ver, global_tex_ver, cur_tex_gen, cur_gy_epoch, touch_stamp, nullptr, g, smp);
            }
            dev->set_texture(tp.stage, tp.slot, g);
            if (tp.sampler_slot >= 0) dev->set_sampler(tp.stage, tp.sampler_slot, smp);
        }
        for (size_t i = smp_lo; i < smp_hi; ++i) {
            const auto& is = plan.layout->inline_samplers[i];
            dev->set_sampler(is.stage, is.slot, is.sampler);
        }
    };
    const auto& lay = *plan.layout;
    bind_stage(0, lay.vs_cb_count, 0, lay.vs_texel_count, 0, lay.vs_tex_count, 0, lay.vs_smp_count);
    bind_stage(lay.vs_cb_count, plan.cbs.size(), lay.vs_texel_count, plan.texel_patches.size(), lay.vs_tex_count,
               plan.textures.size(), lay.vs_smp_count, lay.inline_samplers.size());

    static gfx::DrawCall geometry;
    geometry.vs = pc.programs.vs;
    geometry.ps = pc.programs.ps;
    if (state_override) {
        geometry.state = *state_override;
        geometry.state.front_ccw = cam.into_texture ^ neg_det;
    } else if (any_state_ovr) {
        const Props state_props{override_props, &material->props, &sd, nullptr};
        geometry.state = resolve_state(pass.state, state_props, cam.into_texture ^ neg_det);
    } else {
        geometry.state = plan.base_state;
        geometry.state.front_ccw = cam.into_texture ^ neg_det;
    }
    if (g_light_scissor_active) geometry.state.scissor = true;
    if (g_stencil_override || g_reserved_stencil_bits) {
        apply_engine_stencil(geometry.state, g_stencil_override, g_reserved_stencil_bits);
    }
    geometry.attribs = call.attribs;
    geometry.attrib_count = call.attrib_count;
    geometry.present_semantics = call.present_semantics;
    const int sc = call.stream_count < 0 ? 0 : (call.stream_count > 16 ? 16 : call.stream_count);
    geometry.stream_count = sc;
    for (int i = 0; i < sc; ++i) geometry.streams[i] = call.streams[i];
    geometry.index_buffer = call.index_buffer;
    geometry.index32 = call.index32;
    geometry.topology = call.topology;
    geometry.index_count = call.index_count;
    geometry.instance_count = call.instance_count;
    geometry.first_index = call.first_index;
    geometry.base_vertex = call.base_vertex;
    geometry.uniform_buffers = call.uniform_buffers;
    if (call.vertex_source && !call.vertex_source->resolve(geometry.vs, geometry)) return false;
    if (ranges && range_count > 0) {
        return dev->draw_indexed_ranges(geometry, ranges, range_count);
    }
    return dev->draw_checked(geometry);
}

bool execute_pass_draw_plan_runs_with_overrides(gfx::Device* dev, Material* material, const ShaderData& sd,
                                                const ShaderPass& pass, Material::PassCache& pc,
                                                const PropertySheet* override_props, const Matrix4& world,
                                                const gfx::DrawCall& call, bool world_is_identity = false,
                                                DrawMatrixScratch* scratch = nullptr,
                                                const gfx::DrawIndexRange* ranges = nullptr, size_t range_count = 0,
                                                const CamEnv* known_cam = nullptr) {
    const CamEnv* cam_ptr = nullptr;
    std::optional<DrawMatrixScratch> local_scratch;
    DrawMatrixScratch* use_scratch = scratch ? scratch : &local_scratch.emplace();
    Material::PassDrawPlan& plan = ensure_and_update_pass_draw_plan(
        material, sd, pass, pc, DrawPlanKind::Direct, world, world_is_identity, cam_ptr, use_scratch, known_cam);
    const bool neg_det = world_has_neg_det(world, world_is_identity, use_scratch);
    return submit_pass_draw_plan_with_overrides(dev, material, sd, pass, pc, plan, *cam_ptr, neg_det, override_props,
                                                call, nullptr, ranges, range_count);
}

void build_sprite_override_sheet(PropertySheet& out, Texture* main_tex, Texture* alpha_tex,
                                 const SpriteSecondaryTexRef* sec_tex, size_t sec_count, const PropertySheet* mpb) {
    const PlainSpriteIds& sids = plain_sprite_ids();
    if (mpb && !mpb->all().empty()) out = *mpb;
    else out.clear();
    if (!out.find(sids.main_tex)) out.set_texture(sids.main_tex, main_tex);
    if (alpha_tex) {
        if (!out.find(sids.alpha_tex)) out.set_texture(sids.alpha_tex, alpha_tex);
        if (!out.find(sids.enable_ext_alpha)) out.set_float(sids.enable_ext_alpha, 1.0f);
    } else {
        if (!out.find(sids.enable_ext_alpha)) out.set_float(sids.enable_ext_alpha, 0.0f);
    }
    for (size_t i = 0; i < sec_count; ++i) {
        if (sec_tex[i].prop_id <= 0 || !sec_tex[i].texture || sec_tex[i].texture->is_destroyed()) continue;
        if (!out.find(sec_tex[i].prop_id)) out.set_texture(sec_tex[i].prop_id, sec_tex[i].texture);
    }
    const float one[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    if (!out.find(sids.renderer_color)) out.set_vector(sids.renderer_color, one);
    if (!out.find(sids.flip)) out.set_vector(sids.flip, one);
}

void execute_pass_draw_plan_with_sprite_overrides(gfx::Device* dev, Material* material, const ShaderData& sd,
                                                  const ShaderPass& pass, Material::PassCache& pc, Texture* main_tex,
                                                  Texture* alpha_tex, const SpriteSecondaryTexRef* sec_tex,
                                                  size_t sec_count, const PropertySheet* mpb, const Matrix4& world,
                                                  const gfx::DrawCall& call, bool world_is_identity,
                                                  DrawMatrixScratch* scratch = nullptr,
                                                  const CamEnv* known_cam = nullptr) {
    const CamEnv* cam_ptr = nullptr;
    DrawMatrixScratch local_scratch;
    DrawMatrixScratch* use_scratch = scratch ? scratch : &local_scratch;
    Material::PassDrawPlan& plan = ensure_and_update_pass_draw_plan(
        material, sd, pass, pc, DrawPlanKind::PlainSprite, world, world_is_identity, cam_ptr, use_scratch, known_cam);
    const CamEnv& cam = *cam_ptr;
    const bool neg_det = world_has_neg_det(world, world_is_identity, use_scratch);
    const PlainSpriteIds& sids = plain_sprite_ids();

    struct ActiveOvr {
        int32_t prop = -1;
        const PropValue* pv = nullptr;
        Texture* tex = nullptr;
        float scalar = 0.0f;
        bool is_scalar = false;
    };
    constexpr size_t kStackOvr = 16;
    ActiveOvr stack_ovrs[kStackOvr];
    static std::vector<ActiveOvr> heap_ovrs;
    ActiveOvr* ovrs = stack_ovrs;
    size_t ovr_count = 0;
    bool using_heap = false;
    auto push_ovr = [&](const ActiveOvr& o) {
        if (!using_heap) {
            if (ovr_count < kStackOvr) {
                stack_ovrs[ovr_count++] = o;
                return;
            }
            heap_ovrs.assign(stack_ovrs, stack_ovrs + ovr_count);
            using_heap = true;
        }
        heap_ovrs.push_back(o);
        ovrs = heap_ovrs.data();
        ovr_count = heap_ovrs.size();
    };

    bool any_state_ovr = false;
    if (mpb) {
        for (const auto& kv : mpb->all()) {
            if (!plan.reads_prop(kv.first)) continue;
            push_ovr({kv.first, &kv.second, nullptr, 0.0f, false});
            if (plan.reads_state_prop(kv.first)) any_state_ovr = true;
        }
    }
    const bool mpb_has_alpha = mpb && mpb->find(sids.alpha_tex) != nullptr;
    const bool mpb_has_ext = mpb && mpb->find(sids.enable_ext_alpha) != nullptr;
    if (alpha_tex) {
        if (!mpb_has_alpha && plan.reads_prop(sids.alpha_tex)) {
            push_ovr({sids.alpha_tex, nullptr, alpha_tex, 0.0f, false});
            if (plan.reads_state_prop(sids.alpha_tex)) any_state_ovr = true;
        }
        if (!mpb_has_ext && plan.reads_prop(sids.enable_ext_alpha)) {
            push_ovr({sids.enable_ext_alpha, nullptr, nullptr, 1.0f, true});
            if (plan.reads_state_prop(sids.enable_ext_alpha)) any_state_ovr = true;
        }
    }
    for (size_t i = 0; i < sec_count; ++i) {
        const int32_t pid = sec_tex[i].prop_id;
        Texture* t = sec_tex[i].texture;
        if (pid <= 0 || !t || t->is_destroyed()) continue;
        if (pid == sids.main_tex || pid == sids.enable_ext_alpha || (alpha_tex && pid == sids.alpha_tex)) continue;
        if (mpb && mpb->find(pid) != nullptr) continue;
        bool dup = false;
        for (size_t j = 0; j < ovr_count; ++j) {
            if (ovrs[j].prop == pid) {
                dup = true;
                break;
            }
        }
        if (dup) continue;
        if (!plan.reads_prop(pid)) continue;
        push_ovr({pid, nullptr, t, 0.0f, false});
        if (plan.reads_state_prop(pid)) any_state_ovr = true;
    }

    if (ovr_count == 0) {
        submit_pass_draw_plan_body(dev, material, sd, pc, plan, cam, neg_det, main_tex, call);
        return;
    }

    auto find_ovr = [&](int32_t pid) -> const ActiveOvr* {
        for (size_t i = 0; i < ovr_count; ++i)
            if (ovrs[i].prop == pid) return &ovrs[i];
        return nullptr;
    };

    struct PatchOp {
        uint16_t cb_idx;
        uint8_t derived_kind;
        const CBParam* cp;
        const ActiveOvr* ovr;
    };
    constexpr size_t kStackPatches = 32;
    PatchOp stack_patches[kStackPatches];
    static std::vector<PatchOp> heap_patches;
    PatchOp* patches = stack_patches;
    size_t patch_count = 0;
    bool patches_heap = false;
    uint64_t dirty_cb_mask = 0;
    const size_t n_cbs = plan.cbs.size();
    static std::vector<uint8_t> dirty_cb_big;
    if (n_cbs > 64) dirty_cb_big.assign(n_cbs, 0);
    auto mark_cb_dirty = [&](uint16_t ci) {
        if (ci < 64) dirty_cb_mask |= (uint64_t(1) << ci);
        else dirty_cb_big[ci] = 1;
    };
    auto is_cb_dirty = [&](size_t ci) -> bool {
        return ci < 64 ? ((dirty_cb_mask >> ci) & 1ull) != 0 : dirty_cb_big[ci] != 0;
    };

    const auto& pidx = plan.layout->param_index;
    for (size_t oi = 0; oi < ovr_count; ++oi) {
        const ActiveOvr& o = ovrs[oi];
        auto it = std::lower_bound(pidx.begin(), pidx.end(), o.prop,
                                   [](const Material::PassDrawPlan::ParamEntry& e, int32_t p) { return e.prop < p; });
        for (; it != pidx.end() && it->prop == o.prop; ++it) {
            if (it->derived_kind != Derived::None &&
                (find_ovr(it->cp->prop) != nullptr || global_properties().find(it->cp->prop) != nullptr))
                continue;
            mark_cb_dirty(it->cb_idx);
            const PatchOp op{it->cb_idx, it->derived_kind, it->cp, &o};
            if (!patches_heap) {
                if (patch_count < kStackPatches) {
                    stack_patches[patch_count++] = op;
                    continue;
                }
                heap_patches.assign(stack_patches, stack_patches + patch_count);
                patches_heap = true;
            }
            heap_patches.push_back(op);
            patches = heap_patches.data();
            patch_count = heap_patches.size();
        }
    }

    alignas(16) uint8_t stack_cb[4096];
    static std::vector<uint8_t> heap_cb;
    const auto& mall = material->props.all();
    const uint64_t mat_tex_ver = material->props.texture_version();
    const uint64_t cur_tex_gen = plan.textures.empty() ? 0ull : texture_asset_state_generation();
    const uint64_t global_tex_ver = plan.textures.empty() ? 0ull : global_properties().texture_version();
    const uint64_t cur_gy_epoch = plan.textures.empty() ? 0ull : texture_asset_retire_epoch();
    const uint32_t touch_stamp = plan.textures.empty() ? 0u : (uint32_t(frame_number()) + 1u);

    auto bind_stage = [&](size_t cb_lo, size_t cb_hi, size_t txl_lo, size_t txl_hi, size_t tex_lo, size_t tex_hi,
                          size_t smp_lo, size_t smp_hi) {
        for (size_t i = txl_lo; i < txl_hi; ++i) {
            auto& tp = plan.texel_patches[i];
            if (find_ovr(tp.base_prop) != nullptr || find_ovr(tp.cp->prop) != nullptr) continue;
            Texture* t = nullptr;
            if (tp.is_sprite_main) {
                t = (main_tex && !main_tex->is_destroyed()) ? main_tex : nullptr;
            } else if (tp.mat_idx >= 0) {
                Texture* bt = mall[size_t(tp.mat_idx)].second.texture();
                t = (bt && !bt->is_destroyed()) ? bt : nullptr;
            } else if (const PropValue* gv = global_properties().find(tp.base_prop)) {
                Texture* bt = gv->texture();
                t = (bt && !bt->is_destroyed()) ? bt : nullptr;
            }
            int iw = 4, ih = 4;
            if (t) t->sampled_size(iw, ih);
            if (tp.last_w != iw || tp.last_h != ih) {
                const float w = float(iw), h = float(ih);
                const float v[4] = {1.0f / w, 1.0f / h, w, h};
                auto& cb = plan.cbs[tp.cb_idx];
                write_fast_vec(*tp.cp, v, cb.bytes.data(), cb.bytes.size());
                plan.bump_cb(tp.cb_idx, next_cb_version());
                tp.last_w = iw;
                tp.last_h = ih;
            }
        }
        for (size_t i = cb_lo; i < cb_hi; ++i) {
            auto& cb = plan.cbs[i];
            if (!is_cb_dirty(i)) {
                dev->set_constants_borrowed(cb.stage, cb.slot, cb.bytes.data(), cb.bytes.size(), cb.version);
                continue;
            }
            const size_t sz = cb.bytes.size();
            uint8_t* dst = stack_cb;
            if (sz > sizeof(stack_cb)) {
                heap_cb.resize(sz);
                dst = heap_cb.data();
            }
            std::memcpy(dst, cb.bytes.data(), sz);
            for (size_t pi = 0; pi < patch_count; ++pi) {
                const PatchOp& op = patches[pi];
                if (op.cb_idx != i) continue;
                const ActiveOvr& o = *op.ovr;
                if (op.derived_kind == Derived::None) {
                    if (o.pv) {
                        if (o.pv->type() == PropValue::Type::Texture) {
                            zero_param_registers(*op.cp, dst, sz);
                        } else {
                            write_prop_value_fast(*op.cp, *o.pv, dst, sz);
                        }
                    } else if (o.is_scalar) {
                        const float v[4] = {o.scalar, 0.0f, 0.0f, 0.0f};
                        write_fast_vec(*op.cp, v, dst, sz);
                    } else {
                        zero_param_registers(*op.cp, dst, sz);
                    }
                } else if (op.derived_kind == Derived::ST) {
                    float st[4] = {1.0f, 1.0f, 0.0f, 0.0f};
                    if (o.pv) o.pv->copy_st(st);
                    write_fast_vec(*op.cp, st, dst, sz);
                } else if (op.derived_kind == Derived::TexelSize) {
                    Texture* bt = o.pv ? o.pv->texture() : o.tex;
                    Texture* t = (bt && !bt->is_destroyed()) ? bt : nullptr;
                    int iw = 4, ih = 4;
                    if (t) t->sampled_size(iw, ih);
                    const float w = float(iw), h = float(ih);
                    const float v[4] = {1.0f / w, 1.0f / h, w, h};
                    write_fast_vec(*op.cp, v, dst, sz);
                } else {
                    const float hdr[4] = {1.0f, 1.0f, 0.0f, 0.0f};
                    write_fast_vec(*op.cp, hdr, dst, sz);
                }
            }
            bind_overridden_cb(dev, cb, dst, sz, world_is_identity);
        }
        for (size_t i = tex_lo; i < tex_hi; ++i) {
            auto& tp = plan.textures[i];
            if (tp.kind == Material::PassDrawPlan::TexPlan::LightTexture) {
                bind_plan_light_texture(dev, sd, tp, pc.programs);
                continue;
            }
            gfx::Texture* g = nullptr;
            gfx::Sampler smp{};
            if (const ActiveOvr* o = find_ovr(tp.prop)) {
                Texture* bt = o->pv ? o->pv->texture() : o->tex;
                Texture* t = (bt && !bt->is_destroyed()) ? bt : nullptr;
                g = t ? t->gpu() : nullptr;
                if (!g) {
                    if (!tp.default_gpu) tp.default_gpu = default_for(&sd, tp.prop);
                    g = tp.default_gpu;
                }
                smp = t ? t->sampler() : gfx::Sampler();
            } else {
                resolve_cached_tex_plan(tp, sd, mall, mat_tex_ver, global_tex_ver, cur_tex_gen, cur_gy_epoch, touch_stamp, main_tex, g, smp);
            }
            dev->set_texture(tp.stage, tp.slot, g);
            if (tp.sampler_slot >= 0) dev->set_sampler(tp.stage, tp.sampler_slot, smp);
        }
        for (size_t i = smp_lo; i < smp_hi; ++i) {
            const auto& is = plan.layout->inline_samplers[i];
            dev->set_sampler(is.stage, is.slot, is.sampler);
        }
    };
    const auto& lay = *plan.layout;
    bind_stage(0, lay.vs_cb_count, 0, lay.vs_texel_count, 0, lay.vs_tex_count, 0, lay.vs_smp_count);
    bind_stage(lay.vs_cb_count, plan.cbs.size(), lay.vs_texel_count, plan.texel_patches.size(), lay.vs_tex_count,
               plan.textures.size(), lay.vs_smp_count, lay.inline_samplers.size());

    static gfx::DrawCall geometry;
    geometry.vs = pc.programs.vs;
    geometry.ps = pc.programs.ps;
    if (any_state_ovr) {
        static PropertySheet state_ovr_sheet;
        build_sprite_override_sheet(state_ovr_sheet, main_tex, alpha_tex, sec_tex, sec_count, mpb);
        const Props state_props{&state_ovr_sheet, &material->props, &sd, nullptr};
        geometry.state = resolve_state(pass.state, state_props, cam.into_texture ^ neg_det);
    } else {
        geometry.state = plan.base_state;
        geometry.state.front_ccw = cam.into_texture ^ neg_det;
    }
    if (g_light_scissor_active) geometry.state.scissor = true;
    if (g_stencil_override || g_reserved_stencil_bits) {
        apply_engine_stencil(geometry.state, g_stencil_override, g_reserved_stencil_bits);
    }
    geometry.attribs = call.attribs;
    geometry.attrib_count = call.attrib_count;
    geometry.present_semantics = call.present_semantics;
    const int sc = call.stream_count < 0 ? 0 : (call.stream_count > 16 ? 16 : call.stream_count);
    geometry.stream_count = sc;
    for (int i = 0; i < sc; ++i) geometry.streams[i] = call.streams[i];
    geometry.index_buffer = call.index_buffer;
    geometry.index32 = call.index32;
    geometry.topology = call.topology;
    geometry.index_count = call.index_count;
    geometry.instance_count = call.instance_count;
    geometry.first_index = call.first_index;
    geometry.base_vertex = call.base_vertex;
    dev->draw(geometry);
}

// --- lit draws ----------------------------------------------------------------------------------------------------

}  // namespace

// A lit material's passes as plans draw them: entry 0/1 the ForwardBase pass without/with VERTEXLIGHT_ON, 2.. the
// ForwardAdd pass per AddKind. Each is a PassCache (variants, programs, plans) marked lit, resolved on first use.
struct Material::LitPasses {
    int32_t shader_id = 0;
    const ShaderData* sd = nullptr;
    const SubShader* sub = nullptr;
    const gfx::Device* dev = nullptr;
    uint64_t global_kw_gen = ~uint64_t(0);
    uint64_t mat_kw_ver = 0;
    size_t mat_kw_count = 0;
    int base_index = -1;
    int add_index = -1;
    static constexpr int kEntries = 2 + int(AddKind::Count);
    Material::PassCache entries[kEntries];
    bool resolved[kEntries] = {};
    bool onepass_checked = false;
    OnePassLightMode onepass_mode = OnePassLightMode::Off;
    bool allows_lit_sprite_batch = false;
    std::optional<bool> sprite_spot_pair[2];     // base without/with vertex lights paired with SPOT
    std::optional<bool> sprite_grid_pair[2][2];  // [base_vl][point]: compatible_sprite_spot_pair(..., wide_grid=true)
    bool sprite_grid_vs_checked[2] = {};
    gfx::Program* sprite_grid_vs[2] = {};
    // Cached opaque-defer state safety & blend write masks (invalidated on material/global state changes).
    uint64_t opaque_state_mat_ver = ~uint64_t(0);
    uint64_t opaque_state_gprops_ver = ~uint64_t(0);
    uint64_t opaque_state_glayout_ver = ~uint64_t(0);
    bool opaque_state_has_global_dep = false;
    uint8_t opaque_base_checked = 0;
    uint8_t opaque_base_safe = 0;
    uint8_t opaque_base_wm[2] = {};
    uint16_t opaque_add_checked[2] = {};
    uint16_t opaque_add_safe[2] = {};
    uint16_t opaque_add_occluded[2] = {};
    uint8_t opaque_add_wm[2][int(AddKind::Count)] = {};
};

void Material::LitPassesDeleter::operator()(Material::LitPasses* p) const { delete p; }

namespace {

Material::LitPasses& lit_passes(const Material* mat, const ShaderData& sd, const SubShader* sub, int base_index) {
    if (!mat->pass_cache_) mat->pass_cache_ = std::make_unique<Material::PassCaches>();
    auto& lp = mat->pass_cache_->lit;
    if (!lp) lp.reset(new Material::LitPasses());
    Material::LitPasses& l = *lp;
    const gfx::Device* dev = device();
    const uint64_t ggen = global_keywords_generation();
    if (l.shader_id != mat->shader->instance_id || l.sd != &sd || l.sub != sub || l.dev != dev ||
        l.global_kw_gen != ggen || l.mat_kw_ver != mat->keywords_version || l.mat_kw_count != mat->keywords.size() ||
        l.base_index != base_index) {
        l.shader_id = mat->shader->instance_id;
        l.sd = &sd;
        l.sub = sub;
        l.dev = dev;
        l.global_kw_gen = ggen;
        l.mat_kw_ver = mat->keywords_version;
        l.mat_kw_count = mat->keywords.size();
        l.base_index = base_index;
        const ShaderPass* add = add_pass_of(*sub);
        l.add_index = add ? int(add - sub->passes.data()) : -1;
        for (int i = 0; i < Material::LitPasses::kEntries; i++) {
            l.entries[i] = Material::PassCache{};
            l.resolved[i] = false;
        }
        l.onepass_checked = false;
        for (auto& pair : l.sprite_spot_pair) pair.reset();
        for (auto& row : l.sprite_grid_pair)
            for (auto& pair : row) pair.reset();
        for (int i = 0; i < 2; ++i) {
            l.sprite_grid_vs_checked[i] = false;
            l.sprite_grid_vs[i] = nullptr;
        }
        l.onepass_mode = OnePassLightMode::Off;
        l.allows_lit_sprite_batch = false;
        l.opaque_state_mat_ver = ~uint64_t(0);
        l.opaque_state_has_global_dep = false;
        l.opaque_base_checked = 0;
        l.opaque_add_checked[0] = l.opaque_add_checked[1] = 0;
        l.opaque_add_occluded[0] = l.opaque_add_occluded[1] = 0;
    }
    return l;
}

Material::PassCache* lit_entry(Material::LitPasses& l, const Material* mat, const ShaderData& sd, const SubShader* sub,
                               int entry) {
    Material::PassCache& pc = l.entries[entry];
    if (!l.resolved[entry]) {
        l.resolved[entry] = true;
        pc.lit = true;
        const int pass_index = entry < 2 ? l.base_index : l.add_index;
        if (pass_index >= 0) {
            static std::vector<std::string> kw;
            kw.assign(mat->keywords.begin(), mat->keywords.end());
            if (entry < 2) {
                add_base_keywords(kw, entry == 1);
            } else {
                append_add_keywords(kw, AddKind(entry - 2));
            }
            const ShaderPass& pass = sub->passes[size_t(pass_index)];
            const ProgramVariant* vs = select_variant(sd, pass.vs, kw);
            const ProgramVariant* ps = select_variant(sd, pass.ps, kw);
            if (vs && ps) {
                const bool spot_cookie = (entry == 2 + int(AddKind::SpotCookie));
                const PairPrograms pp = pair_programs(*vs, *ps, spot_cookie);
                if (pp.vs && pp.ps) {
                    pc.vs = vs;
                    pc.ps = ps;
                    pc.programs = pp;
                    pc.vs_channel_mask = compute_vs_channel_mask(pp.vs);
                    pc.single_pass_index = pass_index;
                    pc.valid_single_pass = true;
                }
            }
        }
    }
    return pc.valid_single_pass ? &pc : nullptr;
}

OnePassLightMode resolve_lit_onepass(Material::LitPasses& l, const Material* mat, const ShaderData& sd,
                                     const SubShader* sub) {
    if (!l.onepass_checked) {
        l.onepass_checked = true;
        l.onepass_mode = OnePassLightMode::Off;
        l.allows_lit_sprite_batch = false;
        const Material::PassCache* vl = lit_entry(l, mat, sd, sub, 1);
        if (vl && vl->vs && vl->ps && variant_reads_vertex_lights(vl->vs)) {
            l.onepass_mode = OnePassLightMode::Enabled;
        }
        if (l.onepass_mode != OnePassLightMode::Off) {
            const Material::PassCache* b0 = lit_entry(l, mat, sd, sub, 0);
            if (b0 && b0->vs && b0->ps) {
                const CgProgram* cg0 = pick_cg_pair_program(b0->vs->cg, b0->ps->cg, b0->vs->key.shader,
                                                            b0->vs->key.pass, b0->vs->key.keywords,
                                                            b0->ps->key.keywords);
                const CgProgram* cg_vl = pick_cg_pair_program(vl->vs->cg, vl->ps->cg, vl->vs->key.shader,
                                                              vl->vs->key.pass, vl->vs->key.keywords,
                                                              vl->ps->key.keywords);
                if (cg0 && cg0->allows_lit_sprite_batch && cg_vl && cg_vl->allows_lit_sprite_batch &&
                    !subshader_disables_batching(*sub) &&
                    programs_allow_batching(b0->programs.vs, b0->programs.ps) &&
                    programs_allow_batching(vl->programs.vs, vl->programs.ps)) {
                    l.allows_lit_sprite_batch = true;
                }
            }
        }
    }
    return l.onepass_mode;
}

// Each pass may use different registers. GXM resolves _MainTex by name, while the draw plan sets
// its texture and sampler by property. Both must refer exclusively to the sprite's own binding.
bool sprite_spot_main_sampler(const ProgramVariant& ps) {
    const gfx::ProgramLayout::TextureSlot* main = nullptr;
    for (const auto& t : ps.layout.textures) {
        if (t.name != "_MainTex") continue;
        if (main) return false;
        main = &t;
    }
    // GXM has 16 slots per stage. An implicit sampler could retain state from another draw.
    if (!main || main->slot < 0 || main->slot >= 16 || main->sampler_slot < 0 || main->sampler_slot >= 16)
        return false;
    bool bound = false;
    for (const auto& t : ps.textures) {
        if (t.slot != main->slot && t.sampler_slot != main->sampler_slot) continue;
        if (bound || t.slot != main->slot || t.sampler_slot != main->sampler_slot ||
            t.prop != builtins().main_tex || t.dim != 2)
            return false;
        bound = true;
    }
    for (const auto& s : ps.samplers)
        if (s.slot == main->sampler_slot) return false;
    return bound;
}

// A Cg program registered by a port can replace either stage pair, even for a built-in shader name.
// Check the actual selected variants, including defines derived from their constant layouts.
bool compatible_sprite_spot_pair(const Material::PassCache& base, const Material::PassCache& add,
                                 bool point = false, bool wide_grid = false) {
    auto keyword = [](const ProgramVariant& v, const char* k) {
        return std::find(v.key.keywords.begin(), v.key.keywords.end(), k) != v.key.keywords.end();
    };
    auto has = [](const ProgramVariant& v, const char* name) {
        for (const auto& c : v.layout.constants)
            if (c.name == name) return true;
        return false;
    };
    for (auto* pc : {&base, &add}) {
        const auto& vs = *pc->vs;
        const auto& ps = *pc->ps;
        const auto* cg = pick_cg_pair_program(vs.cg, ps.cg, vs.key.shader, vs.key.pass, vs.key.keywords, ps.key.keywords);
        const int pass = pc == &base ? 0 : 1;
        if (!cg || cg->game || !cg->sprite_spot_scissor || cg->pass != pass || pc->single_pass_index != pass ||
            vs.key.pass != pass || ps.key.pass != pass || cg->shader != vs.key.shader || cg->shader != ps.key.shader ||
            pc->programs.ps->blend_override || (!wide_grid && keyword(vs, "PIXELSNAP_ON")) ||
            keyword(ps, "ETC1_EXTERNAL_ALPHA") || !sprite_spot_main_sampler(ps) ||
            !has(vs, "unity_ObjectToWorld") || (!has(vs, "glstate_matrix_mvp") && !has(vs, "unity_MatrixVP")))
            return false;
    }
    for (const char* k : {"_MainTex_ST", "_Color", "_RendererColor", "_Flip", "glstate_matrix_mvp"})
        if (has(*base.vs, k) != has(*add.vs, k)) return false;
    if (wide_grid && keyword(*base.vs, "PIXELSNAP_ON") != keyword(*add.vs, "PIXELSNAP_ON")) return false;
    const char* required = point ? "POINT" : "SPOT";
    const char* forbidden = point ? "SPOT" : "POINT";
    return keyword(*add.ps, required) && !keyword(*add.ps, forbidden) && !keyword(*add.vs, forbidden) &&
           !keyword(*add.ps, "RADICAL_SPOT_COOKIE") &&
           (has(*add.vs, "unity_WorldToLight") || has(*add.ps, "unity_WorldToLight") ||
            has(*add.vs, "_LightMatrix0") || has(*add.ps, "_LightMatrix0"));
}

// Only unbatched plain sprites have a known vertex source, identity shader flip and no overrides.
// Keep the original volume scissor for alpha unless a saturated destination makes the addition a no-op.
struct SpriteSpotDraw {
    const Matrix4& world;
    Texture* main_tex;
    DrawMatrixScratch* scratch = nullptr;
    SpriteSpotPlane plane{};
    bool checked = false, ready = false;

    bool submit(Material* material, const ShaderData& sd, const ShaderPass& pass, Material::PassCache& base,
                Material::PassCache& add, std::optional<bool>& compatible, const CamEnv& cam, const gfx::DrawCall& call,
                const gfx::Viewport* volume) {
        if (!checked) {
            checked = true;
            if (!compatible) compatible = compatible_sprite_spot_pair(base, add);
            const auto* sr = light_target() ? fast_object_cast<SpriteRenderer>(light_target()->renderer) : nullptr;
            ready = *compatible && sr && !sr->is_destroyed() && !g_stencil_override && !g_reserved_stencil_bits &&
                    sprite_spot_plane(*sr, world, cam.vp, active_device_viewport(cam), cam.target_w, cam.target_h, plane);
        }
        if (!ready) return false;
        // Recheck for every light. A draw can invalidate the proof or split the scene.
        const bool opaque = device()->target_opaque(active_device_viewport(cam));
        const auto sc = sprite_spot_scissor(plane, *g_lit_block, volume, opaque);
        if (sc.kind == LightScissorKind::Full) return false;

        const CamEnv* current;
        DrawMatrixScratch local_scratch;
        DrawMatrixScratch* use_scratch = scratch ? scratch : &local_scratch;
        auto& plan = ensure_and_update_pass_draw_plan(material, sd, pass, add, DrawPlanKind::PlainSprite, world,
                                                     false, current, use_scratch, &cam);
        const bool neg_det = world_has_neg_det(world, false, use_scratch);
        gfx::PipelineState state = plan.base_state;
        const gfx::BlendState blend = gfx::draw_blend(add.programs.ps, state.blend);
        const bool replay_alpha = (blend.write_mask & 1) != 0;
        if (state.zwrite || state.stencil.enabled || state.scissor || blend.src != 1 || blend.dst != 1 || blend.op ||
            !(blend.write_mask & 14) || (replay_alpha && (blend.src_alpha != 1 || blend.dst_alpha != 1 || blend.op_alpha)))
            return false;

        // The shader adds tinted alpha even outside the cone. Unless saturated, replay that
        // channel once with the base vertex program and bindings, using the add pass's depth, cull and blend.
        // One/One RGB is independent of destination alpha, including where sprite triangles overlap.
        gfx::Device* dev = device();
        // submit_pass_draw_plan_body inherits the volume installed by begin_forward_add_scissor.
        // Leave it in place for alpha and restore it after the narrower RGB draw.
        if (sc.requires_alpha_program && !replay_alpha) return false;
        if (replay_alpha && !opaque) {
            state.blend.write_mask = 1;
            auto* alpha = dev->sprite_alpha_program(base.programs.vs, base.programs.ps, base.ps->layout, state.blend);
            if (sc.requires_alpha_program && !alpha) return false;
            submit_pass_draw_plan_body(dev, material, sd, base, *base.plan_sprite, cam, neg_det, main_tex, call,
                                       &state, alpha);
        }
        if (sc.kind == LightScissorKind::Clipped) {
            if (!opaque) state.blend.write_mask = blend.write_mask & 14;
            state.scissor = true;
            dev->set_scissor(sc.rect);
            submit_pass_draw_plan_body(dev, material, sd, add, plan, cam, neg_det, main_tex, call, &state);
            if (volume) dev->set_scissor(*volume);
        }
        return true;
    }
};

// Ensures `plan_sprite` exists and its `base_state` matches the material's current properties without
// patching per-camera/per-draw/per-light CBs (for passes inspected only for state compatibility, e.g. draw_light_grid).
const gfx::PipelineState& ensure_pass_draw_plan_state(Material* material, const ShaderData& sd, const ShaderPass& pass,
                                                      Material::PassCache& pc, DrawPlanKind kind) {
    auto& plan_ptr = (kind == DrawPlanKind::PlainSprite)        ? pc.plan_sprite
                     : (kind == DrawPlanKind::PlainParticle)    ? pc.plan_particle
                     : (kind == DrawPlanKind::PlainParticleTex) ? pc.plan_particle_tex
                                                                : pc.plan_direct;
    const bool plain_sprite = (kind == DrawPlanKind::PlainSprite);
    const uint64_t mat_lver = material->props.layout_version();
    bool need_build = !plan_ptr || plan_ptr->mat_layout_ver != mat_lver;
    if (!need_build && !update_plan_globals(*plan_ptr, material, sd, pass, plain_sprite)) {
        need_build = true;
    }
    if (need_build) {
        if (!plan_ptr) plan_ptr.reset(new Material::PassDrawPlan());
        build_pass_draw_plan(*plan_ptr, material, sd, pass, *pc.vs, *pc.ps, pc.programs, kind, pc.lit);
        return plan_ptr->base_state;
    }
    Material::PassDrawPlan& plan = *plan_ptr;
    const uint64_t mat_pver = material->props.value_version();
    if (plan.mat_props_ver != mat_pver && !plan.mat_state_deps.empty()) {
        const auto& mall = material->props.all();
        bool state_changed = false;
        for (auto& sd_dep : plan.mat_state_deps) {
            const float cur = mall[sd_dep.prop_idx].second.as_float();
            if (std::memcmp(&cur, &sd_dep.value, sizeof(float)) != 0) {
                sd_dep.value = cur;
                state_changed = true;
            }
        }
        if (state_changed) {
            const bool plain_sprite = (kind == DrawPlanKind::PlainSprite);
            const Props state_props{plain_sprite ? &plain_sprite_ids().state_sheet : nullptr, &material->props, &sd,
                                    nullptr};
            plan.base_state = resolve_state(pass.state, state_props, false);
        }
    }
    return plan.base_state;
}

inline uint64_t hash_grid_bytes64(uint64_t h, const void* ptr, size_t n) {
    const auto* p = static_cast<const uint8_t*>(ptr);
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t v;
        std::memcpy(&v, p + i, 8);
        h = (h ^ v) * 0x100000001b3ull;
    }
    for (; i < n; ++i) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

inline gfx::Viewport union_viewport(const gfx::Viewport& a, const gfx::Viewport& b) {
    if (a.width <= 0 || a.height <= 0) return b;
    if (b.width <= 0 || b.height <= 0) return a;
    const int x0 = std::min(a.x, b.x);
    const int y0 = std::min(a.y, b.y);
    const int x1 = std::max(a.x + a.width, b.x + b.width);
    const int y1 = std::max(a.y + a.height, b.y + b.height);
    return {x0, y0, x1 - x0, y1 - y0};
}

inline bool viewport_contains(const gfx::Viewport& outer, const gfx::Viewport& inner) {
    return inner.x >= outer.x && inner.y >= outer.y &&
           inner.x + inner.width <= outer.x + outer.width &&
           inner.y + inner.height <= outer.y + outer.height;
}

// Reuse lattice-aligned CPU light grids across sprites sharing camera, viewport, sprite Z and
// canonical additive light blocks. Stores plain CPU bytes only (never device textures).
struct LightGridCacheEntry {
    bool valid = false;
    uint64_t stamp = 0;
    uint64_t key_hash = 0;
    Matrix4 cam_vp{};
    gfx::Viewport vp{};
    float z = 0.0f;
    int step = 0;
    unsigned add_count = 0;
    AddKind kinds[32]{};
    struct LightSig {
        float pos[4];
        float color[4];
        float m[16];
    } lights[32]{};
    SpriteLightGrid grid;

    bool key_matches(const Matrix4& cvp, const gfx::Viewport& v, float pz, int st, const ObjectLights& ol,
                     const uint8_t* order, uint64_t kh) const {
        if (!valid || key_hash != kh || step != st || add_count != ol.add_count ||
            std::memcmp(&z, &pz, sizeof(float)) != 0 || vp.x != v.x || vp.y != v.y || vp.width != v.width ||
            vp.height != v.height || std::memcmp(cam_vp.m, cvp.m, sizeof(cam_vp.m)) != 0)
            return false;
        for (unsigned i = 0; i < add_count; ++i) {
            const unsigned oi = order[i];
            if (kinds[i] != ol.add_kind[oi]) return false;
            const auto& l = *ol.add[oi];
            if (std::memcmp(lights[i].pos, l.light_pos, sizeof(l.light_pos)) != 0 ||
                std::memcmp(lights[i].color, l.light_color, sizeof(l.light_color)) != 0 ||
                std::memcmp(lights[i].m, l.world_to_light, sizeof(l.world_to_light)) != 0)
                return false;
        }
        return true;
    }

    bool covers(const gfx::Viewport& vis) const {
        const int rx = vis.x / step * step;
        const int ry = vis.y / step * step;
        const int rw = (vis.width + vis.x - rx + step - 1) / step + 1;
        const int rh = (vis.height + vis.y - ry + step - 1) / step + 1;
        return rx >= grid.x && ry >= grid.y &&
               rx + (rw - 1) * step <= grid.x + (grid.w - 1) * step &&
               ry + (rh - 1) * step <= grid.y + (grid.h - 1) * step;
    }
};

const SpriteLightGrid* compute_or_reuse_light_grid(const SpriteSpotPlane& plane, const Matrix4& cam_vp,
                                                   const gfx::Viewport& vp, const ObjectLights& ol,
                                                   const ObjectLights* shared_ol, uint64_t shared_sig_hash,
                                                   int step) {
    constexpr size_t kSlots = 8;
    static LightGridCacheEntry cache[kSlots];
    static uint64_t clock = 0;

    // Tracks per-(Z, step) sprite count, light-pixel work, covered union rect, and viewport light/camera
    // stability across consecutive frames so static-light multi-sprite planes amortize one shared full-viewport
    // grid across frames while dynamic-light planes only share/expand when cheaper within a single frame.
    struct ZPlaneStats {
        bool valid = false;
        float z = 0.0f;
        int step = 0;
        uint64_t stamp = 0;
        int cur_frame = -1;
        uint32_t cur_sprites = 0;
        int64_t cur_cost = 0;
        gfx::Viewport cur_union{};
        uint64_t cur_shared_hash = 0;
        Matrix4 cur_cam_vp{};
        gfx::Viewport cur_vp{};

        int prev_frame = -1;
        uint32_t prev_sprites = 0;
        int64_t prev_cost = 0;
        gfx::Viewport prev_union{};
        uint64_t prev_shared_hash = 0;
        Matrix4 prev_cam_vp{};
        gfx::Viewport prev_vp{};
    };
    constexpr size_t kZTrack = 16;
    static ZPlaneStats z_track[kZTrack];
    static uint64_t z_clock = 0;

    const float pz = plane.lo.z;
    const int cur_frame = player::state.frame_count;
    ZPlaneStats* zs = nullptr;
    size_t z_victim = 0;
    uint64_t z_oldest = UINT64_MAX;
    for (size_t i = 0; i < kZTrack; ++i) {
        if (z_track[i].valid && z_track[i].step == step && std::memcmp(&z_track[i].z, &pz, sizeof(float)) == 0) {
            zs = &z_track[i];
            break;
        }
        if (!z_track[i].valid) {
            z_victim = i;
            z_oldest = 0;
        } else if (z_track[i].stamp < z_oldest) {
            z_oldest = z_track[i].stamp;
            z_victim = i;
        }
    }
    if (!zs) {
        zs = &z_track[z_victim];
        *zs = ZPlaneStats{};
        zs->valid = true;
        zs->z = pz;
        zs->step = step;
    }
    zs->stamp = ++z_clock;
    if (zs->cur_frame != cur_frame) {
        if (zs->cur_frame >= 0 && cur_frame > zs->cur_frame && cur_frame - zs->cur_frame <= 2) {
            zs->prev_frame = zs->cur_frame;
            zs->prev_sprites = zs->cur_sprites;
            zs->prev_cost = zs->cur_cost;
            zs->prev_union = zs->cur_union;
            zs->prev_shared_hash = zs->cur_shared_hash;
            zs->prev_cam_vp = zs->cur_cam_vp;
            zs->prev_vp = zs->cur_vp;
        } else if (zs->cur_frame >= 0) {
            zs->prev_frame = -1;
            zs->prev_sprites = 0;
            zs->prev_cost = 0;
            zs->prev_union = {};
            zs->prev_shared_hash = 0;
        }
        zs->cur_frame = cur_frame;
        zs->cur_sprites = 0;
        zs->cur_cost = 0;
        zs->cur_union = {};
        zs->cur_shared_hash = 0;
    }
    const int64_t sprite_area = int64_t(plane.visible.width) * plane.visible.height;
    ++zs->cur_sprites;
    zs->cur_cost += sprite_area * int64_t(ol.add_count);
    zs->cur_union = union_viewport(zs->cur_union, plane.visible);
    if (shared_ol && shared_sig_hash) zs->cur_shared_hash = shared_sig_hash;
    zs->cur_cam_vp = cam_vp;
    zs->cur_vp = vp;

    const bool vp_valid = vp.x >= 0 && vp.y >= 0 && vp.width > 0 && vp.height > 0 &&
                          vp.width <= 960 - vp.x && vp.height <= 544 - vp.y;
    const bool prev_valid = (zs->prev_frame >= 0 && cur_frame > zs->prev_frame && cur_frame - zs->prev_frame <= 2);
    const bool shared_lights_static =
        prev_valid && shared_ol && shared_sig_hash != 0 && zs->prev_shared_hash == shared_sig_hash;
    const bool cam_static = prev_valid && zs->prev_vp.x == vp.x && zs->prev_vp.y == vp.y &&
                            zs->prev_vp.width == vp.width && zs->prev_vp.height == vp.height &&
                            std::memcmp(zs->prev_cam_vp.m, cam_vp.m, sizeof(cam_vp.m)) == 0;
    const bool reusable_across_frames = shared_lights_static && cam_static;

    // For single-frame sharing (dynamic lights or moving camera), prefer the padded previous-frame union rect
    // when it still covers this sprite; otherwise fall back to the full viewport.
    gfx::Viewport dyn_expand_rect = vp;
    if (vp_valid && prev_valid && zs->prev_union.width > 0 && zs->prev_union.height > 0) {
        const int px0 = std::max(vp.x, zs->prev_union.x - step);
        const int py0 = std::max(vp.y, zs->prev_union.y - step);
        const int px1 = std::min(vp.x + vp.width, zs->prev_union.x + zs->prev_union.width + step);
        const int py1 = std::min(vp.y + vp.height, zs->prev_union.y + zs->prev_union.height + step);
        const gfx::Viewport padded{px0, py0, std::max(0, px1 - px0), std::max(0, py1 - py0)};
        if (padded.width > 0 && padded.height > 0 && viewport_contains(padded, plane.visible)) {
            dyn_expand_rect = padded;
        }
    }
    const int64_t per_sprite_overhead = int64_t(step) * step * 64;
    const int64_t dyn_expand_area = int64_t(dyn_expand_rect.width) * dyn_expand_rect.height;
    const int64_t prev_work_with_overhead =
        prev_valid && zs->prev_sprites >= 2
            ? zs->prev_cost + int64_t(zs->prev_sprites - 1) * per_sprite_overhead
            : 0;
    // Account for light_grid_cell_bounds() clamping localized lights to a fraction of dyn_expand_rect while
    // still keeping high-light-count dynamic scenes (e.g. 16-24 rotating spotlights) on tight per-sprite grids.
    const bool shared_single_frame_win =
        vp_valid && shared_ol && prev_valid && zs->prev_sprites >= 2 &&
        ((shared_lights_static && shared_ol->add_count <= 8) ||
         2 * prev_work_with_overhead > dyn_expand_area * int64_t(shared_ol->add_count));

    const bool use_shared =
        shared_ol != nullptr &&
        (shared_ol->add_count <= ol.add_count || (reusable_across_frames && zs->prev_sprites >= 2) ||
         shared_single_frame_win);
    const ObjectLights& active_ol = use_shared ? *shared_ol : ol;

    // Canonicalize light order by LightBlock pointer (stable within a frame; additive lighting is commutative).
    uint8_t order[32];
    for (unsigned i = 0; i < active_ol.add_count; ++i) order[i] = uint8_t(i);
    for (unsigned i = 1; i < active_ol.add_count; ++i) {
        const uint8_t v = order[i];
        const auto* kv = active_ol.add[v];
        unsigned j = i;
        while (j > 0 && active_ol.add[order[j - 1]] > kv) {
            order[j] = order[j - 1];
            --j;
        }
        order[j] = v;
    }

    uint64_t light_hash = 0xcbf29ce484222325ull;
    if (use_shared && shared_sig_hash != 0) {
        // layer_shared_grid_lights emits FrameLight blocks in ascending pointer order and hashes the same bytes.
        light_hash = shared_sig_hash;
    } else {
        for (unsigned i = 0; i < active_ol.add_count; ++i) {
            const unsigned oi = order[i];
            const uint8_t kbyte = uint8_t(active_ol.add_kind[oi]);
            const auto& l = *active_ol.add[oi];
            light_hash = hash_grid_bytes64(light_hash, &kbyte, sizeof(kbyte));
            light_hash = hash_grid_bytes64(light_hash, l.light_pos, sizeof(l.light_pos));
            light_hash = hash_grid_bytes64(light_hash, l.light_color, sizeof(l.light_color));
            light_hash = hash_grid_bytes64(light_hash, l.world_to_light, sizeof(l.world_to_light));
        }
        if (!light_hash) light_hash = 1ull;
    }
    uint64_t kh = light_hash;
    kh = hash_grid_bytes64(kh, cam_vp.m, sizeof(cam_vp.m));
    kh = hash_grid_bytes64(kh, &vp, sizeof(vp));
    kh = hash_grid_bytes64(kh, &pz, sizeof(pz));
    kh = hash_grid_bytes64(kh, &step, sizeof(step));
    kh = hash_grid_bytes64(kh, &active_ol.add_count, sizeof(active_ol.add_count));

    size_t same_key_slot = kSlots;
    size_t victim = 0;
    uint64_t oldest = UINT64_MAX;
    for (size_t i = 0; i < kSlots; ++i) {
        if (cache[i].key_matches(cam_vp, vp, pz, step, active_ol, order, kh)) {
            if (cache[i].covers(plane.visible)) {
                cache[i].stamp = ++clock;
                return &cache[i].grid;
            }
            same_key_slot = i;
        }
        if (!cache[i].valid) {
            victim = i;
            oldest = 0;
        } else if (cache[i].stamp < oldest) {
            oldest = cache[i].stamp;
            victim = i;
        }
    }

    bool expand = false;
    gfx::Viewport expand_rect = vp;
    if (vp_valid) {
        if (reusable_across_frames && (same_key_slot < kSlots || zs->prev_sprites >= 2)) {
            expand = true;
            expand_rect = vp;
        } else if (!prev_valid && same_key_slot < kSlots) {
            expand = true;
            expand_rect = vp;
        } else if (use_shared && shared_single_frame_win) {
            expand = true;
            expand_rect = dyn_expand_rect;
        } else if (!use_shared && same_key_slot < kSlots && prev_valid && zs->prev_sprites >= 2 &&
                   2 * prev_work_with_overhead > dyn_expand_area * int64_t(active_ol.add_count)) {
            expand = true;
            expand_rect = dyn_expand_rect;
        }
    }

    SpriteSpotPlane compute_plane = plane;
    if (expand) compute_plane.visible = expand_rect;

    const size_t slot = (expand && same_key_slot < kSlots) ? same_key_slot : victim;
    auto& e = cache[slot];
    if (!e.grid.compute(compute_plane, cam_vp, vp, active_ol, step)) {
        if (!expand || !e.grid.compute(plane, cam_vp, vp, active_ol, step)) return nullptr;
    }
    e.valid = true;
    e.stamp = ++clock;
    e.key_hash = kh;
    e.cam_vp = cam_vp;
    e.vp = vp;
    e.z = pz;
    e.step = step;
    e.add_count = active_ol.add_count;
    for (unsigned i = 0; i < active_ol.add_count; ++i) {
        const unsigned oi = order[i];
        e.kinds[i] = active_ol.add_kind[oi];
        const auto& l = *active_ol.add[oi];
        std::memcpy(e.lights[i].pos, l.light_pos, sizeof(l.light_pos));
        std::memcpy(e.lights[i].color, l.light_color, sizeof(l.light_color));
        std::memcpy(e.lights[i].m, l.world_to_light, sizeof(l.world_to_light));
    }
    return &e.grid;
}

// Fused single-pass blending is equivalent to ForwardBase (One/OneMinusSrcAlpha) + ForwardAdd (One/One)
// only when the mesh covers each pixel at most once. Verify the sprite draws as a single non-overlapping
// 2-triangle quad (two triangles sharing one diagonal edge with opposite vertices strictly on opposite
// sides of that edge in XY). When PIXELSNAP_ON is active, also validate the projected screen-space
// vertices after pixel rounding so snapping cannot fold a concave/skewed quad across its diagonal.
bool sprite_mesh_is_non_overlapping_quad(const Sprite& sp, const SpriteRenderer& sr, const Matrix4& world,
                                         const Matrix4& cam_vp, int target_w, int target_h, bool pixel_snap) {
    const Sprite::MeshView dm = sp.draw_mesh();
    if (dm.vertex_count != 4 || dm.index_count != 6 || !dm.positions || !dm.indices) return false;
    const uint16_t t0[3] = {dm.indices[0], dm.indices[1], dm.indices[2]};
    const uint16_t t1[3] = {dm.indices[3], dm.indices[4], dm.indices[5]};
    for (int i = 0; i < 3; ++i) {
        if (t0[i] >= 4 || t1[i] >= 4) return false;
        if (t0[i] == t0[(i + 1) % 3] || t1[i] == t1[(i + 1) % 3]) return false;
    }
    uint16_t shared[2]{};
    int n_shared = 0;
    uint16_t opp0 = 4, opp1 = 4;
    for (int i = 0; i < 3; ++i) {
        bool in_t1 = (t0[i] == t1[0] || t0[i] == t1[1] || t0[i] == t1[2]);
        if (in_t1) {
            if (n_shared < 2) shared[n_shared] = t0[i];
            ++n_shared;
        } else {
            opp0 = t0[i];
        }
    }
    if (n_shared != 2 || opp0 >= 4) return false;
    for (int i = 0; i < 3; ++i) {
        if (t1[i] != shared[0] && t1[i] != shared[1]) opp1 = t1[i];
    }
    if (opp1 >= 4 || opp1 == opp0) return false;
    const Vector3& a = dm.positions[shared[0]];
    const Vector3& b = dm.positions[shared[1]];
    const Vector3& c = dm.positions[opp0];
    const Vector3& d = dm.positions[opp1];
    const double dx = double(b.x) - double(a.x);
    const double dy = double(b.y) - double(a.y);
    const double s0 = dx * (double(c.y) - double(a.y)) - dy * (double(c.x) - double(a.x));
    const double s1 = dx * (double(d.y) - double(a.y)) - dy * (double(d.x) - double(a.x));
    if (!std::isfinite(s0) || !std::isfinite(s1) || !((s0 > 0.0 && s1 < 0.0) || (s0 < 0.0 && s1 > 0.0)))
        return false;
    if (!pixel_snap) return true;
    // Project through MVP and apply builtin_cg.cpp's PIXELSNAP_ON rounding: round(ndc.xy * half_size).
    const Matrix4 mvp = cam_vp * world;
    const double hx = double(target_w) * 0.5;
    const double hy = double(target_h) * 0.5;
    double px[4]{}, py[4]{};
    const float fx = sr.flip_x ? -1.0f : 1.0f;
    const float fy = sr.flip_y ? -1.0f : 1.0f;
    for (int i = 0; i < 4; ++i) {
        const double lx = double(dm.positions[i].x) * fx;
        const double ly = double(dm.positions[i].y) * fy;
        const double lz = double(dm.positions[i].z);
        const double cx = mvp.m[0] * lx + mvp.m[4] * ly + mvp.m[8] * lz + mvp.m[12];
        const double cy = mvp.m[1] * lx + mvp.m[5] * ly + mvp.m[9] * lz + mvp.m[13];
        const double cw = mvp.m[3] * lx + mvp.m[7] * ly + mvp.m[11] * lz + mvp.m[15];
        if (!std::isfinite(cx) || !std::isfinite(cy) || !std::isfinite(cw) || !(cw > 1e-6)) return false;
        px[i] = (cx / cw) * hx;
        py[i] = (cy / cw) * hy;
    }
    const double qa_x = std::round(px[shared[0]]), qa_y = std::round(py[shared[0]]);
    const double qb_x = std::round(px[shared[1]]), qb_y = std::round(py[shared[1]]);
    const double qc_x = std::round(px[opp0]), qc_y = std::round(py[opp0]);
    const double qd_x = std::round(px[opp1]), qd_y = std::round(py[opp1]);
    // Axis-aligned ortho rectangles (no XY shear/perspective in MVP and exact bit-identical local X/Y
    // on shared edges) evaluate identical float32 screen X/Y on each edge, so rounding cannot fold
    // them as long as snapped dimensions are nonzero.
    const bool ortho_axis_aligned_mvp =
        std::fabs(mvp.m[1]) == 0.0f && std::fabs(mvp.m[4]) == 0.0f &&
        std::fabs(mvp.m[3]) == 0.0f && std::fabs(mvp.m[7]) == 0.0f;
    const bool local_aa_rect =
        (c.x == a.x && c.y == b.y && d.x == b.x && d.y == a.y) ||
        (c.x == b.x && c.y == a.y && d.x == a.x && d.y == b.y);
    const bool aa_rect = ortho_axis_aligned_mvp && local_aa_rect;
    const double qdx = qb_x - qa_x;
    const double qdy = qb_y - qa_y;
    const double qs0 = qdx * (qc_y - qa_y) - qdy * (qc_x - qa_x);
    const double qs1 = qdx * (qd_y - qa_y) - qdy * (qd_x - qa_x);
    if (!((qs0 > 0.0 && qs1 < 0.0) || (qs0 < 0.0 && qs1 > 0.0))) return false;
    if (aa_rect) return std::fabs(px[shared[1]] - px[shared[0]]) > 1.0 && std::fabs(py[shared[1]] - py[shared[0]]) > 1.0;
    // General snapped quad: each rounded vertex can disagree by up to +/- 1 px per axis between CPU
    // double and GPU float32 rounding (difference vectors by +/- 2 px), bounding cross-product error
    // strictly by 2 * (|qdx| + |qdy| + |qcx| + |qcy|) + 8 via the triangle inequality.
    const double m0 = 2.0 * (std::fabs(qdx) + std::fabs(qdy) + std::fabs(qc_x - qa_x) + std::fabs(qc_y - qa_y)) + 8.0;
    const double m1 = 2.0 * (std::fabs(qdx) + std::fabs(qdy) + std::fabs(qd_x - qa_x) + std::fabs(qd_y - qa_y)) + 8.0;
    return std::fabs(qs0) > m0 && std::fabs(qs1) > m1;
}

bool draw_light_grid(SpriteSpotDraw& sprite, Material* material, const ShaderData& sd, const SubShader* sub,
                     Material::LitPasses& lp, Material::PassCache& base, const ObjectLights& ol,
                     const CamEnv& cam, const gfx::DrawCall& c, bool fused) {
    auto* dev = device();
    const int step = dev->sprite_grid_spacing();
    if (!step) return false;
    static const bool allow_fused = env_switch("RADICAL_GRID_FUSED", true);
    if (fused && !allow_fused) return false;
    static const auto grid_limit =
        env_switch("RADICAL_GRID_COMPLEX", false) ? SpritePlaneLimit::ComplexGrid : SpritePlaneLimit::Grid;
    static const bool grid_two = env_switch("RADICAL_GRID_TWO", false);
    static const bool grid_spot = env_switch("RADICAL_GRID_SPOT", false);
    const bool single_spot =
        ol.add_count == 1 && grid_spot && ol.add && ol.add_kind && ol.add[0] && ol.add_kind[0] == AddKind::Spot;
    if (ol.add_count > 32 || (ol.add_count < 3 && !(ol.add_count == 2 && grid_two) && !single_spot) ||
        g_stencil_override || g_reserved_stencil_bits || !(sprite.world.m[10] > 0) || cam.target_w > 960 ||
        cam.target_h > 544)
        return false;
    const auto vp = active_device_viewport(cam);
    if (!dev->target_opaque(vp)) return false;
    const auto* sr = light_target() ? fast_object_cast<SpriteRenderer>(light_target()->renderer) : nullptr;
    // Snapping shifts the lighting sample by at most half a pixel per axis. The existing two-pixel
    // bounds pad covers it. Draw the original geometry with its original snapped base vertex program.
    const auto limit = fused ? SpritePlaneLimit::QuadGrid : grid_limit;
    SpriteSpotPlane plane{};
    if (!sr || sr->is_destroyed() ||
        !sprite_spot_plane(*sr, sprite.world, cam.vp, vp, cam.target_w, cam.target_h, plane, limit))
        return false;
    const bool pixel_snap =
        base.vs && std::find(base.vs->key.keywords.begin(), base.vs->key.keywords.end(), "PIXELSNAP_ON") !=
                       base.vs->key.keywords.end();
    if (fused && (!sr->sprite || !sprite_mesh_is_non_overlapping_quad(*sr->sprite, *sr, sprite.world, cam.vp,
                                                                      cam.target_w, cam.target_h, pixel_snap)))
        return false;
    // For one or two lights, building a grid on smaller sprites can cost more than the saved GPU work.
    if (ol.add_count <= 2 && !plane.covers_eighth(vp)) return false;
    if (single_spot) {
        // Keep a single spotlight on the normal scissored path when it misses or illuminates less than
        // an eighth of the viewport, so empty draws are skipped and small cones stay exact and cheap.
        const auto sc = sprite_spot_scissor(plane, *ol.add[0], nullptr, true);
        if (sc.kind == LightScissorKind::Empty) return false;
        if (sc.kind == LightScissorKind::Clipped &&
            int64_t(8) * sc.rect.width * sc.rect.height < int64_t(vp.width) * vp.height)
            return false;
    }
    gfx::PipelineState add_state{};
    const int vl_idx = ol.vertex_lights ? 1 : 0;
    bool seen[2]{};
    bool has_add_state = false;
    for (unsigned i = 0; i < ol.add_count; ++i) {
        const auto kind = ol.add_kind[i];
        if (kind != AddKind::Point && kind != AddKind::Spot) return false;
        const bool point = kind == AddKind::Point;
        if (seen[point]) continue;
        seen[point] = true;
        auto* a = lit_entry(lp, material, sd, sub, 2 + int(kind));
        if (!a) return false;
        std::optional<bool>& compat = lp.sprite_grid_pair[vl_idx][point ? 1 : 0];
        if (!compat) compat = compatible_sprite_spot_pair(base, *a, point, true);
        if (!*compat) return false;
        const auto& st = ensure_pass_draw_plan_state(material, sd, sub->passes[size_t(lp.add_index)], *a,
                                                     DrawPlanKind::PlainSprite);
        const auto& blend = st.blend;
        if (st.zwrite || st.stencil.enabled || st.scissor || blend.src != 1 || blend.dst != 1 || blend.op ||
            blend.src_alpha != 1 || blend.dst_alpha != 1 || blend.op_alpha || blend.write_mask != 15) return false;
        if (has_add_state &&
            (st.ztest != add_state.ztest || st.cull != add_state.cull || st.front_ccw != add_state.front_ccw ||
             st.depth_clip != add_state.depth_clip || st.offset_factor != add_state.offset_factor ||
             st.offset_units != add_state.offset_units))
            return false;
        add_state = st;
        has_add_state = true;
    }
    if (fused) {
        g_lit_block = ol.base;
        const CamEnv* base_cam;
        ensure_and_update_pass_draw_plan(material, sd, sub->passes[size_t(base.single_pass_index)], base,
                                         DrawPlanKind::PlainSprite, sprite.world, false, base_cam);
    }
    if (!base.plan_sprite) return false;
    gfx::PipelineState draw_state = add_state;
    if (fused) {
        const auto& bst = base.plan_sprite->base_state;
        const auto& bb = bst.blend;
        if (bst.zwrite || bst.stencil.enabled || bst.scissor || bb.src != 1 || bb.dst != 10 || bb.op ||
            bb.src_alpha != 1 || bb.dst_alpha != 10 || bb.op_alpha || bb.write_mask != 15)
            return false;
        if (bst.ztest != add_state.ztest || bst.cull != add_state.cull || bst.front_ccw != add_state.front_ccw ||
            bst.depth_clip != add_state.depth_clip || bst.offset_factor != add_state.offset_factor ||
            bst.offset_units != add_state.offset_units)
            return false;
        bool has_light_color = false, has_light_pos = false;
        for (const auto& k : base.ps->layout.constants) {
            if (k.name == "_LightColor0") has_light_color = true;
            if (k.name == "_WorldSpaceLightPos0") has_light_pos = true;
        }
        if (!has_light_color || !has_light_pos) return false;
        draw_state = bst;
    }
    // The base draw plan will bind its own resources again after the grid bindings.
    for (const auto& t : base.ps->layout.textures)
        if (t.slot == 15 || t.sampler_slot == 15 || t.name == "_Grid") return false;
    for (const auto& t : base.ps->textures)
        if (t.slot == 15 || t.sampler_slot == 15) return false;
    for (const auto& s : base.ps->samplers)
        if (s.slot == 15) return false;
    for (const auto& k : base.ps->layout.constants)
        if (k.slot == 7 || k.name == "_GridST") return false;
    for (const auto& s : base.plan_sprite->layout->inline_samplers)
        if (s.stage == gfx::Stage::Fragment && s.slot == 15) return false;
    if (!lp.sprite_grid_vs_checked[vl_idx]) {
        lp.sprite_grid_vs_checked[vl_idx] = true;
        lp.sprite_grid_vs[vl_idx] = sprite_grid_vertex_program(*base.vs, *base.ps);
    }
    gfx::Program* grid_vs = lp.sprite_grid_vs[vl_idx];
    if (!grid_vs) return false;
    auto* ps = fused
                   ? dev->sprite_grid_base_program(grid_vs, base.programs.ps, base.ps->layout, draw_state.blend)
                   : dev->sprite_grid_program(grid_vs, base.programs.ps, base.ps->layout, draw_state.blend);
    if (!ps) return false;
    ObjectLights shared_ol;
    uint64_t shared_sig_hash = 0;
    const bool have_shared =
        layer_shared_grid_lights(ol, cam.vp, vp, plane.lo.z, step, shared_ol, &shared_sig_hash);
    const SpriteLightGrid* grid =
        compute_or_reuse_light_grid(plane, cam.vp, vp, ol, have_shared ? &shared_ol : nullptr, shared_sig_hash, step);
    if (!grid) return false;
    auto tex = dev->sprite_grid_texture_versioned(grid->w, grid->h, grid->bytes.data(), grid->content_version);
    if (!tex || !dev->target_opaque(vp)) return false;
    float clip_st[4];
    grid->clip_st(vp, clip_st);
    dev->set_texture(gfx::Stage::Fragment, 15, tex.get());
    dev->set_sampler(gfx::Stage::Fragment, 15, {gfx::Filter::Bilinear, gfx::Wrap::Clamp, gfx::Wrap::Clamp});
    dev->set_constants(gfx::Stage::Fragment, 7, clip_st, 16);
    g_lit_block = ol.base;
    g_light_scissor_active = false;
    const bool neg_det = matrix_det3(sprite.world) < 0.0f;
    submit_pass_draw_plan_body(dev, material, sd, base, *base.plan_sprite, cam, neg_det, sprite.main_tex, c,
                               &draw_state, ps, grid_vs);
    dev->set_texture(gfx::Stage::Fragment, 15, nullptr);
    return true;
}

// Draws a lit material (its camera pass is ForwardBase, `base_index`) for the current light target: the base pass,
// then one ForwardAdd pass per further per-pixel light. `exec(pass, pass_cache, call)` draws one of them the way the
// caller's fast path draws its single pass.
template <class Exec>
void draw_lit(Material* material, const ShaderData& sd, const SubShader* sub, Material::PassCache& base_pc,
              const gfx::DrawCall& call, Exec&& exec, SpriteSpotDraw* sprite = nullptr,
              const CamEnv* known_cam = nullptr) {
    const int base_index = base_pc.single_pass_index;
    if (!lighting_matters(base_pc.light_reads)) {
        // No light and no ambient it reads: the unlit draw, as before lights existed.
        exec(sub->passes[size_t(base_index)], base_pc, call);
        return;
    }
    Material::LitPasses& lp = lit_passes(material, sd, sub, base_index);
    const OnePassLightMode op_mode =
        sprite_onepass_lights_enabled() ? resolve_lit_onepass(lp, material, sd, sub) : OnePassLightMode::Off;
    const ObjectLights& ol = object_lights(op_mode);
    Material::PassCache* b = lit_entry(lp, material, sd, sub, ol.vertex_lights ? 1 : 0);
    constexpr uint8_t kHaveBothNT = gfx::DrawCall::kSemanticMaskValid | gfx::DrawCall::kSemanticNormal |
                                    gfx::DrawCall::kSemanticTangent;
    uint8_t need_nt_mask = 3u;
    static_assert(int(AddKind::Count) <= 16, "AddKind bitmask width");
    Material::PassCache* cached_add_pc[int(AddKind::Count)] = {};
    uint16_t cached_add_mask = 0u;
    if ((call.present_semantics & kHaveBothNT) != kHaveBothNT) {
        need_nt_mask = b ? uint8_t((b->vs_channel_mask >> 1) & 3u) : 0u;
        if (ol.add_count && lp.add_index >= 0 && need_nt_mask != 3u) {
            for (uint32_t i = 0; i < ol.add_count; ++i) {
                const int ak = int(forward_kind(ol, i, material));
                const uint16_t bit = uint16_t(1u << ak);
                if (cached_add_mask & bit) continue;
                cached_add_mask |= bit;
                Material::PassCache* a = lit_entry(lp, material, sd, sub, 2 + ak);
                cached_add_pc[ak] = a;
                if (a) {
                    need_nt_mask |= uint8_t((a->vs_channel_mask >> 1) & 3u);
                    if (need_nt_mask == 3u) break;
                }
            }
        }
    }
    std::optional<NormalFallback> fallback;
    const gfx::DrawCall& c = with_default_normals(call, fallback, need_nt_mask);
    const CamEnv* cam_ptr = known_cam;
    if (b) {
        if (ol.add_count && lp.add_index >= 0 && sprite) {
            if (!cam_ptr) cam_ptr = &current_cam_env();
            if (draw_light_grid(*sprite, material, sd, sub, lp, *b, ol, *cam_ptr, c, true)) {
                g_lit_block = nullptr;
                return;
            }
        }
        g_lit_block = ol.base;
        g_light_scissor_active = false;
        exec(sub->passes[size_t(base_index)], *b, c);
    }
    if (ol.add_count && lp.add_index >= 0) {
        const CamEnv& cam = cam_ptr ? *cam_ptr : current_cam_env();
        if (sprite && b && b->plan_sprite && draw_light_grid(*sprite, material, sd, sub, lp, *b, ol, cam, c, false)) {
            g_lit_block = nullptr;
            return;
        }
        for (uint32_t i = 0; i < ol.add_count; i++) {
            gfx::Viewport volume;
            if (!begin_forward_add_scissor(ol, i, cam, &volume)) continue;
            const AddKind kind = forward_kind(ol, i, material);
            const int ak = int(kind);
            const uint16_t bit = uint16_t(1u << ak);
            Material::PassCache* a = nullptr;
            if (cached_add_mask & bit) {
                a = cached_add_pc[ak];
            } else {
                a = lit_entry(lp, material, sd, sub, 2 + ak);
                cached_add_pc[ak] = a;
                cached_add_mask |= bit;
            }
            if (a) {
                g_lit_block = ol.add[i];
                if (sprite && b && b->plan_sprite && kind == AddKind::Spot &&
                    sprite->submit(material, sd, sub->passes[size_t(lp.add_index)], *b, *a,
                                   lp.sprite_spot_pair[ol.vertex_lights], cam, c,
                                   g_light_scissor_active ? &volume : nullptr))
                    continue;
                exec(sub->passes[size_t(lp.add_index)], *a, c);
            }
        }
    }
    g_light_scissor_active = false;
    g_lit_block = nullptr;
}

// --- Deferred opaque ForwardAdd batching (opt-in via RADICAL_OPAQUE_FWDADD_BATCH=1) --------------------------------
//
// Opt-in TBDR/Vita batching toggle (default OFF = 0). When enabled via RADICAL_OPAQUE_FWDADD_BATCH=1 on a
// render target that has an active depth attachment, a contiguous run of opaque meshes (queue <= 2500)
// where ForwardBase overwrites depth and color (zwrite=true, non-blended, ztest Less/LEqual, no stencil,
// no scissor, no fragment depth output) and ForwardAdd is pure additive with matching rasterizer coverage
// (zwrite=false, ztest Equal/LEqual, matching cull/depth_clip/depth_bias, additive blend One/SrcAlpha/Zero
// + One, no stencil, no fragment depth output, write_mask subset of ForwardBase) defers ForwardAdd passes
// after ForwardBase and groups them by (light_index, vs, ps, material) to eliminate per-mesh program,
// blend, depth, scissor, texture, and fragment constant-buffer ping-ponging.
//
// Documented opt-in invariants (verified per game/port before enabling):
// - No overlapping coplanar meshes that depend on strict interleaved ForwardAdd overwrite order.
// - ForwardBase and ForwardAdd produce matching fragment depth/coverage (no divergent vertex displacement
//   or discard masks between Base and Add passes).
// - Additive light accumulation order is order-independent (acceptable FP16 rounding differences across
//   lights when regrouped by camera light index).

inline bool active_target_has_depth() {
    // Backbuffer (g_target_rt == nullptr) owns a depth-stencil attachment on both D3D11 and GXM.
    // Offscreen RenderTextures have depth storage only when depth_format != fmt::None and depth exists.
    return !detail::g_target_rt ||
           (detail::g_target_rt->depth_format != fmt::None && detail::g_target_rt->depth != nullptr);
}

bool is_safe_opaque_base_state(const gfx::PipelineState& st, const gfx::Program* ps) {
    if (!ps || ps->writes_depth) return false;
    if (!st.zwrite || st.stencil.enabled || st.scissor) return false;
    // Reversed-Z: 5 = ShaderLab Less, 7 = ShaderLab LEqual.
    if (st.ztest != 5 && st.ztest != 7) return false;
    const gfx::BlendState b = gfx::draw_blend(ps, st.blend);
    if (b.enabled()) return false;
    // Must overwrite at least RGB (ColorMask RGB = 14 or RGBA = 15).
    return (b.write_mask & 14u) == 14u;
}

// True when ForwardBase unconditionally writes depth (Less/LEqual, zwrite, !may_discard, !writes_depth,
// no stencil/scissor) on matching rasterizer state and ForwardAdd tests strictly less (reversed-Z 5 =
// ShaderLab Less) with no depth/stencil writes: under the opaque-ForwardAdd matching-coverage invariant,
// no fragment can satisfy z < z against the depth ForwardBase just wrote, so the pass is a provable no-op
// that can be skipped without flushing deferred opaque ForwardAdd draws.
bool is_strictly_occluded_opaque_add_state(const gfx::PipelineState& add_st, const gfx::Program* add_ps,
                                           const gfx::PipelineState& base_st, const gfx::Program* base_ps) {
    if (!add_ps || !base_ps || add_ps->writes_depth || base_ps->writes_depth) return false;
    if (!base_st.zwrite || base_ps->may_discard || base_st.stencil.enabled || base_st.scissor) return false;
    // Reversed-Z: 5 = ShaderLab Less, 7 = ShaderLab LEqual (reject Always, where self-overlap could overwrite).
    if (base_st.ztest != 5 && base_st.ztest != 7) return false;
    if (add_st.ztest != 5 || add_st.zwrite || add_st.stencil.enabled || add_st.scissor) return false;
    if (add_st.cull != base_st.cull || add_st.depth_clip != base_st.depth_clip) return false;
    if (!(add_st.offset_factor == base_st.offset_factor) || !(add_st.offset_units == base_st.offset_units))
        return false;
    return true;
}

bool is_safe_opaque_add_state(const gfx::PipelineState& add_st, const gfx::Program* add_ps,
                              const gfx::PipelineState& base_st, const gfx::Program* base_ps) {
    if (!add_ps || !base_ps || add_ps->writes_depth || base_ps->writes_depth) return false;
    // When ForwardBase already wrote depth unconditionally on every covered fragment (!base_ps->may_discard)
    // with matching rasterizer state and no SV_Depth, a ForwardAdd pass with Equal/LEqual depth test can only
    // pass where z_add == z_buf, making add_st.zwrite a depth no-op (e.g. Shader Forge ForwardAdd passes).
    if ((add_st.zwrite && base_ps->may_discard) || add_st.stencil.enabled || add_st.scissor) return false;
    // Reversed-Z: 3 = ShaderLab Equal, 7 = ShaderLab LEqual (matching standard forward lighting).
    if (add_st.ztest != 3 && add_st.ztest != 7) return false;
    // Require matching rasterizer depth/coverage state between ForwardBase and ForwardAdd.
    if (add_st.cull != base_st.cull || add_st.depth_clip != base_st.depth_clip) return false;
    if (!(add_st.offset_factor == base_st.offset_factor) || !(add_st.offset_units == base_st.offset_units))
        return false;
    const gfx::BlendState ab = gfx::draw_blend(add_ps, add_st.blend);
    const gfx::BlendState bb = gfx::draw_blend(base_ps, base_st.blend);
    if ((ab.write_mask & ~bb.write_mask) != 0) return false;
    auto src_indep = [](uint8_t f) { return f == 0 || f == 1 || f == 5; };  // Zero, One, SrcAlpha
    if (ab.write_mask & 14u) {
        if (ab.op != 0 || !src_indep(ab.src) || ab.dst != 1) return false;
    }
    if (ab.write_mask & 1u) {
        if (ab.op_alpha != 0 || !src_indep(ab.src_alpha) || ab.dst_alpha != 1) return false;
    }
    return true;
}

// The world, streams, attributes and index ranges are shared by all lights
// queued for one mesh. Keep only light-specific state in the sortable list.
struct OpaqueForwardAddUniformMeta {
    gfx::Stage stage;
    uint32_t slot;
    uint32_t byte_offset;
    uint32_t byte_size;
};

struct OpaqueForwardAddGeometry {
    Matrix4 world;
    DrawMatrixScratch scratch;
    bool world_is_identity = false;
    gfx::DrawCall call;
    const gfx::Program* resolved_vs = nullptr;
    Mesh* rigid_mesh = nullptr;
    int rigid_submesh = -1;
    uint32_t uniform_first = 0;
    uint32_t uniform_count = 0;
    uint32_t attrib_first = 0;
    uint32_t range_first = 0;
    uint32_t range_count = 0;
    // Precomputed once per unique geometry in enqueue_opaque_forward_add() so flush_opaque_forward_add()
    // never recomputes matrix_det3 / attrib scans / stream hashing inside per-light runs.
    bool borrowed_attribs = false;
    bool affine_valid = false;
    bool affine_neg_det = false;
    bool can_cpu_item = false;
    bool can_inst_item = false;
    uint32_t max_inst = 0;
    uint64_t inst_key = 0;

    OpaqueForwardAddGeometry(const Matrix4& w, detail::TransformWorldCache* tc, uint32_t idx, bool identity,
                             const gfx::DrawCall& c, const DrawMatrixScratch& base_scratch,
                             Mesh* mesh = nullptr, int submesh = -1)
        : world(w),
          scratch(base_scratch),
          world_is_identity(identity),
          call(c),
          rigid_mesh(mesh),
          rigid_submesh(submesh) {
        scratch.tcache = tc;
        scratch.world_idx = idx;
    }
};

struct OpaqueForwardAddEntry {
    uint32_t light_index;
    uint32_t geometry;
    const LightBlock* light_block;
    Material* material;
    const ShaderData* sd;
    const ShaderPass* add_pass;
    Material::PassCache* add_pc;
    const gfx::Program* vs;
    const gfx::Program* ps;
    bool has_scissor;
    gfx::Viewport scissor;
};

struct OpaqueForwardAddBatch {
    static constexpr size_t kMaxEntries = 4096;
    std::vector<OpaqueForwardAddEntry> entries;
    std::vector<OpaqueForwardAddGeometry> geometry;
    std::vector<gfx::VertexAttrib> attribs;
    std::vector<gfx::DrawIndexRange> ranges;
    std::vector<uint8_t> uniform_bytes;
    std::vector<OpaqueForwardAddUniformMeta> uniform_metas;
    std::vector<gfx::UniformBufferBinding> uniform_bindings;
    struct SortItem {
        uint64_t key;
        uint32_t idx;
    };
    std::vector<SortItem> order;
    gfx::Device* dev = nullptr;
    const RenderTexture* target_rt = nullptr;
    uint64_t cam_gl_ver = 0;
    uint8_t pending_write_mask = 0;
    bool has_transient_geometry = false;
    bool any_can_cpu = false;
    bool any_can_inst = false;

    void clear() {
        entries.clear();
        geometry.clear();
        attribs.clear();
        ranges.clear();
        uniform_bytes.clear();
        uniform_metas.clear();
        uniform_bindings.clear();
        dev = nullptr;
        target_rt = nullptr;
        cam_gl_ver = 0;
        pending_write_mask = 0;
        has_transient_geometry = false;
        any_can_cpu = false;
        any_can_inst = false;
    }
};

OpaqueForwardAddBatch g_opaque_fwdadd_batch;
bool g_opaque_fwdadd_defer_active = false;
int g_opaque_fwdadd_override = -1;

inline bool opaque_forward_add_can_defer() {
    return g_opaque_fwdadd_defer_active && detail::opaque_forward_add_batch_enabled() && active_target_has_depth();
}

bool opaque_fwdadd_call_can_instance_parts(const gfx::DrawCall& c, const gfx::VertexAttrib* attrs) {
    if (c.uniform_buffers || c.instance_count > 1 || c.topology != gfx::Topology::Triangles ||
        !c.index_count || (c.index_count % 3) != 0 || c.attrib_count > 13 || c.stream_count >= 14)
        return false;
    for (int i = 0; i < c.attrib_count; ++i)
        if (attrs[i].semantic == gfx::Semantic::TexCoord && attrs[i].index >= 4) return false;
    return true;
}

uint64_t opaque_fwdadd_inst_key(const OpaqueForwardAddGeometry& g) {
    auto mix = [](uint64_t h, uint64_t v) -> uint64_t {
        h ^= v;
        return h * 1099511628211ull;
    };
    uint64_t h = 14695981039346656037ull;
    h = mix(h, uint64_t(uintptr_t(g.rigid_mesh)));
    h = mix(h, uint64_t(uint32_t(g.rigid_submesh)));
    h = mix(h, uint64_t(uintptr_t(g.call.index_buffer)));
    h = mix(h, (uint64_t(g.call.index32 ? 1u : 0u) << 32) | uint64_t(g.call.index_count));
    h = mix(h, (uint64_t(g.call.first_index) << 32) | uint64_t(uint32_t(g.call.base_vertex)));
    h = mix(h, (uint64_t(uint32_t(g.call.stream_count)) << 16) | uint64_t(uint32_t(g.call.attrib_count)));
    for (int si = 0; si < g.call.stream_count; ++si) {
        const auto& s = g.call.streams[si];
        h = mix(h, uint64_t(uintptr_t(s.buffer)));
        h = mix(h, ((uint64_t(s.stride) << 32) | uint64_t(s.offset)) ^ (s.instanced ? (1ull << 63) : 0ull));
    }
    return h;
}

bool opaque_fwdadd_same_inst_geometry(const OpaqueForwardAddGeometry& a, const OpaqueForwardAddGeometry& b) {
    if (a.inst_key != b.inst_key || a.rigid_mesh != b.rigid_mesh || a.rigid_submesh != b.rigid_submesh ||
        a.call.index_buffer != b.call.index_buffer || a.call.index32 != b.call.index32 ||
        a.call.index_count != b.call.index_count || a.call.first_index != b.call.first_index ||
        a.call.base_vertex != b.call.base_vertex || a.call.stream_count != b.call.stream_count ||
        a.call.attrib_count != b.call.attrib_count)
        return false;
    for (int si = 0; si < a.call.stream_count; ++si) {
        if (a.call.streams[si].buffer != b.call.streams[si].buffer ||
            a.call.streams[si].stride != b.call.streams[si].stride ||
            a.call.streams[si].offset != b.call.streams[si].offset ||
            a.call.streams[si].instanced != b.call.streams[si].instanced)
            return false;
    }
    return true;
}

void enqueue_opaque_forward_add(uint32_t& geometry, gfx::Device* dev, const CamEnv& cam, uint32_t light_index,
                                const LightBlock* light_block, bool has_scissor, const gfx::Viewport& scissor,
                                Material* material, const ShaderData& sd, const ShaderPass& add_pass,
                                Material::PassCache& add_pc, uint8_t add_write_mask, const Matrix4& world,
                                bool world_is_identity, detail::TransformWorldCache* tcache, uint32_t world_idx,
                                const DrawMatrixScratch& base_scratch, const gfx::DrawCall& call,
                                const gfx::DrawIndexRange* ranges, size_t range_count,
                                Mesh* rigid_mesh = nullptr, int rigid_submesh = -1) {
    auto& b = g_opaque_fwdadd_batch;
    if (detail::g_opaque_fwdadd_has_pending &&
        (b.dev != dev || b.target_rt != detail::g_target_rt || b.cam_gl_ver != cam.gl_ver ||
         b.entries.size() >= OpaqueForwardAddBatch::kMaxEntries)) {
        detail::flush_opaque_forward_add();
    }
    // A capacity flush can split a mesh's lights. So can a change between
    // palette and CPU variants. Share the snapshot across compatible lights.
    if (geometry == UINT32_MAX || b.geometry.empty() ||
        (call.vertex_source && b.geometry[geometry].resolved_vs != add_pc.programs.vs)) {
        // CPU skin fallback can roll the transient ring and flush this batch.
        // Resolve before taking a geometry index or borrowing vector storage.
        std::optional<gfx::DrawCall> resolved;
        if (call.vertex_source && !resolved.emplace(call).resolve_vertices(add_pc.programs.vs)) {
            geometry = UINT32_MAX;
            return;
        }
        Mesh* safe_mesh = (!call.vertex_source && (!ranges || range_count == 0)) ? rigid_mesh : nullptr;
        const int safe_submesh = safe_mesh ? rigid_submesh : -1;
        geometry = uint32_t(b.geometry.size());
        auto& g = b.geometry.emplace_back(world, tcache, world_idx, world_is_identity,
                                          resolved ? *resolved : call, base_scratch, safe_mesh, safe_submesh);
        g.resolved_vs = add_pc.programs.vs;
        if (!safe_mesh) b.has_transient_geometry = true;
        g.uniform_first = uint32_t(b.uniform_metas.size());
        g.uniform_count = 0;
        for (const auto* ub = g.call.uniform_buffers; ub; ub = ub->next) {
            const uint32_t aligned_off = uint32_t((b.uniform_bytes.size() + 15u) & ~size_t(15u));
            const uint32_t sz = (ub->data && ub->size) ? uint32_t(ub->size) : 0u;
            if (sz > 0u) {
                b.uniform_bytes.resize(size_t(aligned_off) + sz);
                std::memcpy(b.uniform_bytes.data() + aligned_off, ub->data, sz);
            }
            b.uniform_metas.push_back({ub->stage, ub->slot, aligned_off, sz});
            ++g.uniform_count;
        }
        g.call.uniform_buffers = nullptr;
        g.call.attrib_count = std::clamp(g.call.attrib_count, 0, 18);
        if (g.call.attrib_count > 0 && g.call.attribs) {
            if (safe_mesh && safe_mesh->has_stable_geo_attribs(g.call.attribs)) {
                g.borrowed_attribs = true;
                g.attrib_first = 0;
            } else {
                g.borrowed_attribs = false;
                g.attrib_first = uint32_t(b.attribs.size());
                b.attribs.insert(b.attribs.end(), g.call.attribs, g.call.attribs + g.call.attrib_count);
                g.call.attribs = nullptr;
            }
        } else {
            g.call.attrib_count = 0;
            g.call.attribs = nullptr;
        }
        g.range_first = uint32_t(b.ranges.size());
        g.range_count = (ranges && range_count > 0) ? uint32_t(range_count) : 0u;
        if (g.range_count > 0) {
            b.ranges.insert(b.ranges.end(), ranges, ranges + g.range_count);
        }
        const bool want_cpu = dynamic_batching_3d_enabled();
        const bool want_inst = gpu_instancing_enabled(dev);
        const bool skip_batch_prep = (!want_cpu && !want_inst) || add_pc.fwdadd_batch_state == 1 ||
                                     (!want_cpu && add_pc.fwdadd_batch_state == 2);
        if (!skip_batch_prep && safe_mesh && g.range_count == 0 && g.uniform_count == 0 &&
            !safe_mesh->positions_collapsed()) {
            bool affine_ok = false;
            bool neg_det = false;
            if (world_is_identity) {
                affine_ok = true;
                neg_det = false;
            } else if (cpu_affine_matrix(g.world)) {
                const float det = matrix_det3(g.world);
                if (std::fabs(det) > 1e-12f) {
                    affine_ok = true;
                    neg_det = det < 0.0f;
                    if (!g.scratch.has_neg_det) {
                        g.scratch.neg_det = neg_det;
                        g.scratch.has_neg_det = true;
                    }
                }
            }
            if (affine_ok) {
                g.affine_valid = true;
                g.affine_neg_det = neg_det;
                if (want_cpu && g.rigid_submesh == 0 && g.call.instance_count <= 1 &&
                    safe_mesh->dynamic_batch_index_count()) {
                    g.can_cpu_item = true;
                    b.any_can_cpu = true;
                }
                if (want_inst && !neg_det) {
                    const gfx::VertexAttrib* attrs =
                        g.call.attrib_count ? (g.borrowed_attribs ? g.call.attribs : (b.attribs.data() + g.attrib_first))
                                            : nullptr;
                    if (opaque_fwdadd_call_can_instance_parts(g.call, attrs)) {
                        const uint32_t mi = gfx::max_instances(g.call.index_count);
                        if (mi >= 2) {
                            g.can_inst_item = true;
                            b.any_can_inst = true;
                            g.max_inst = mi;
                            g.inst_key = opaque_fwdadd_inst_key(g);
                        }
                    }
                }
            }
        }
    }
    if (!detail::g_opaque_fwdadd_has_pending) {
        b.dev = dev;
        b.target_rt = detail::g_target_rt;
        b.cam_gl_ver = cam.gl_ver;
    }
    b.entries.push_back({light_index, geometry, light_block, material, &sd, &add_pass, &add_pc,
                         add_pc.programs.vs, add_pc.programs.ps, has_scissor, scissor});
    b.pending_write_mask |= add_write_mask;
    detail::g_opaque_fwdadd_has_pending = true;
}

bool vs_reads_flip(const ProgramVariant* vs) {
    if (!vs) return false;
    const int32_t flip_id = prop_flip();
    for (const CBLayout& cb : vs->cbs)
        for (const CBParam& cp : cb.params)
            if (cp.prop == flip_id) return true;
    return false;
}
bool ps_reads_object_transform(const ProgramVariant& ps, const gfx::Program& prog);

bool opaque_fwdadd_same_mesh_layout(const Mesh* a, const Mesh* b) {
    if (a == b) return true;
    for (int ch = 0; ch < Mesh::kChannels; ++ch) {
        const MeshBlob *x = a->channel(ch), *y = b->channel(ch);
        const bool hx = (x && x->size > 0);
        const bool hy = (y && y->size > 0);
        if (hx != hy) return false;
        if (hx && (x->format != y->format || x->dim != y->dim)) return false;
    }
    return true;
}

}  // namespace

namespace detail {

bool g_opaque_fwdadd_has_pending = false;

bool opaque_forward_add_batch_enabled() {
    if (g_opaque_fwdadd_override >= 0) return g_opaque_fwdadd_override != 0;
    static const bool on = env_switch("RADICAL_OPAQUE_FWDADD_BATCH", false);
    return on;
}

void set_opaque_forward_add_batch_for_test(int mode) { g_opaque_fwdadd_override = mode; }

void flush_opaque_forward_add() {
    if (!g_opaque_fwdadd_has_pending) return;
    g_opaque_fwdadd_has_pending = false;
    auto& b = g_opaque_fwdadd_batch;
    const size_t n = b.entries.size();
    gfx::Device* dev = device();
    if (!n || !dev || dev != b.dev) {
        b.clear();
        return;
    }
    static profile::Counter* const c_fwdadd = profile::counter("render: fwdadd_flush");
    std::optional<profile::Scope> sc_fwdadd;
    if (profile::enabled()) sc_fwdadd.emplace(c_fwdadd);
    const CamEnv& cur_cam = current_cam_env();
    auto entry_less_same_light = [&](uint32_t ia, uint32_t ib) {
        const auto& a = b.entries[ia];
        const auto& c = b.entries[ib];
        if (a.light_block != c.light_block) return a.light_block < c.light_block;
        if (a.has_scissor != c.has_scissor) return a.has_scissor < c.has_scissor;
        if (a.has_scissor) {
            if (a.scissor.x != c.scissor.x) return a.scissor.x < c.scissor.x;
            if (a.scissor.y != c.scissor.y) return a.scissor.y < c.scissor.y;
            if (a.scissor.width != c.scissor.width) return a.scissor.width < c.scissor.width;
            if (a.scissor.height != c.scissor.height) return a.scissor.height < c.scissor.height;
        }
        if (a.vs != c.vs) return a.vs < c.vs;
        if (a.ps != c.ps) return a.ps < c.ps;
        if (a.material != c.material) return a.material < c.material;
        if (a.add_pass != c.add_pass) return a.add_pass < c.add_pass;
        if (a.add_pc != c.add_pc) return a.add_pc < c.add_pc;
        return ia < ib;
    };
    auto entry_less = [&](uint32_t ia, uint32_t ib) {
        const uint32_t la = b.entries[ia].light_index;
        const uint32_t lb = b.entries[ib].light_index;
        if (la != lb) return la < lb;
        return entry_less_same_light(ia, ib);
    };
    bool already_sorted = true;
    for (size_t i = 1; i < n; ++i) {
        if (!entry_less(uint32_t(i), uint32_t(i - 1))) continue;
        already_sorted = false;
        b.order.resize(n);
        for (size_t j = 0; j < n; ++j) {
            const auto& e = b.entries[j];
            b.order[j] = {(uint64_t(e.light_index) << 1) | uint64_t(e.has_scissor ? 1u : 0u), uint32_t(j)};
        }
        std::sort(b.order.begin(), b.order.end(), [&](const OpaqueForwardAddBatch::SortItem& sa,
                                                      const OpaqueForwardAddBatch::SortItem& sb) {
            const uint32_t la = uint32_t(sa.key >> 1);
            const uint32_t lb = uint32_t(sb.key >> 1);
            if (la != lb) return la < lb;
            return entry_less_same_light(sa.idx, sb.idx);
        });
        break;
    }

    // Vector storage is now stable; materialize linked UniformBufferBinding chains once.
    if (!b.uniform_metas.empty()) {
        b.uniform_bindings.resize(b.uniform_metas.size());
        const uint8_t* udata = b.uniform_bytes.data();
        for (auto& g : b.geometry) {
            if (!g.uniform_count) continue;
            for (uint32_t ui = 0; ui < g.uniform_count; ++ui) {
                const uint32_t idx = g.uniform_first + ui;
                const auto& m = b.uniform_metas[idx];
                auto& dst = b.uniform_bindings[idx];
                dst.stage = m.stage;
                dst.slot = m.slot;
                dst.data = m.byte_size ? (udata + m.byte_offset) : nullptr;
                dst.size = m.byte_size;
                dst.next = (ui + 1u < g.uniform_count) ? &b.uniform_bindings[idx + 1u] : nullptr;
            }
            g.call.uniform_buffers = &b.uniform_bindings[g.uniform_first];
        }
    }

    auto entry_at = [&](size_t idx) -> const OpaqueForwardAddEntry& {
        return b.entries[already_sorted ? idx : b.order[idx].idx];
    };
    auto same_run = [](const OpaqueForwardAddEntry& a, const OpaqueForwardAddEntry& c) -> bool {
        if (a.light_index != c.light_index || a.light_block != c.light_block || a.has_scissor != c.has_scissor ||
            a.vs != c.vs || a.ps != c.ps || a.material != c.material || a.add_pass != c.add_pass ||
            a.add_pc != c.add_pc)
            return false;
        if (a.has_scissor && (a.scissor.x != c.scissor.x || a.scissor.y != c.scissor.y ||
                              a.scissor.width != c.scissor.width || a.scissor.height != c.scissor.height))
            return false;
        return true;
    };

    const bool allow_rollover = !b.has_transient_geometry;
    const bool dev_instancing = b.any_can_inst && gpu_instancing_enabled(dev);
    const bool dev_dyn_batch = b.any_can_cpu && dynamic_batching_3d_enabled();
    static std::vector<uint8_t> run_consumed;
    static std::vector<size_t> cpu_indices;
    static std::vector<size_t> batch_r;
    static std::vector<DynamicMeshBatchItem> cpu_items;
    static std::vector<InstanceRows> inst_rows;
    static std::vector<size_t> inst_r;
    struct InstGroup {
        uint32_t rep_geom = 0;
        int32_t head = -1;
        int32_t tail = -1;
        uint32_t count = 0;
    };
    struct InstNode {
        uint32_t r = 0;
        int32_t next = -1;
    };
    struct InstSlot {
        uint32_t gen = 0;
        uint32_t gid = 0;
    };
    static std::vector<InstGroup> inst_groups;
    static std::vector<InstNode> inst_nodes;
    static std::vector<InstSlot> inst_ht;
    static uint32_t inst_ht_gen = 0;

    // Emits a single unbatched ForwardAdd entry. Within a `same_run` group, the first draw binds
    // invariant CBs, textures, samplers, and base state via the full PassDrawPlan path; subsequent
    // draws in the same run (when `texel_patches` is empty and no unresolved `vertex_source`) skip
    // all invariant guards and texture/sampler rebinds, updating only `per_draw_env_patches` and
    // re-passing `plan.borrowed_cbs` (required by backends whose borrowed CB pointers expire after
    // each draw, such as Vita sceGxm's BorrowedGuard, while still hitting versioned UB/CB skips).
    struct RunFastState {
        Material::PassDrawPlan* plan = nullptr;
        gfx::PipelineState base_state{};
        bool active = false;
    };
    auto draw_single_in_run = [&](const OpaqueForwardAddEntry& e, RunFastState& rf) {
        auto& g = b.geometry[e.geometry];
        if (!g.borrowed_attribs && g.call.attrib_count) g.call.attribs = b.attribs.data() + g.attrib_first;
        const auto* ranges = g.range_count ? b.ranges.data() + g.range_first : nullptr;
        if (rf.active && !g.call.vertex_source) {
            Material::PassDrawPlan& plan = *rf.plan;
            update_plan_per_draw_env(plan, cur_cam, g.world, g.world_is_identity, DrawPlanKind::Direct, &g.scratch);
            if (!plan.borrowed_cbs.empty()) {
                dev->set_constants_borrowed_batch(plan.borrowed_cbs.data(), plan.borrowed_cbs.size());
            }
            const bool neg_det = world_has_neg_det(g.world, g.world_is_identity, &g.scratch);
            static gfx::DrawCall geometry;
            geometry.vs = e.add_pc->programs.vs;
            geometry.ps = e.add_pc->programs.ps;
            geometry.state = rf.base_state;
            geometry.state.front_ccw = cur_cam.into_texture ^ neg_det;
            geometry.attribs = g.call.attribs;
            geometry.attrib_count = g.call.attrib_count;
            const int sc = g.call.stream_count < 0 ? 0 : (g.call.stream_count > 16 ? 16 : g.call.stream_count);
            geometry.stream_count = sc;
            for (int i = 0; i < sc; ++i) geometry.streams[i] = g.call.streams[i];
            geometry.index_buffer = g.call.index_buffer;
            geometry.index32 = g.call.index32;
            geometry.topology = g.call.topology;
            geometry.index_count = g.call.index_count;
            geometry.instance_count = g.call.instance_count;
            geometry.first_index = g.call.first_index;
            geometry.base_vertex = g.call.base_vertex;
            geometry.uniform_buffers = g.call.uniform_buffers;
            if (ranges && g.range_count > 0) {
                dev->draw_indexed_ranges(geometry, ranges, g.range_count);
            } else {
                dev->draw_checked(geometry);
            }
            return;
        }
        const CamEnv* cam_ptr = nullptr;
        Material::PassDrawPlan& plan = ensure_and_update_pass_draw_plan(
            e.material, *e.sd, *e.add_pass, *e.add_pc, DrawPlanKind::Direct, g.world, g.world_is_identity, cam_ptr,
            &g.scratch, &cur_cam);
        const bool neg_det = world_has_neg_det(g.world, g.world_is_identity, &g.scratch);
        submit_pass_draw_plan_body(dev, e.material, *e.sd, *e.add_pc, plan, *cam_ptr, neg_det, nullptr, g.call,
                                   nullptr, nullptr, nullptr, ranges, g.range_count);
        if (plan.texel_patches.empty() && !g.call.vertex_source) {
            rf.plan = &plan;
            rf.base_state = plan.base_state;
            if (g_light_scissor_active) rf.base_state.scissor = true;
            if (g_stencil_override || g_reserved_stencil_bits) {
                apply_engine_stencil(rf.base_state, g_stencil_override, g_reserved_stencil_bits);
            }
            rf.active = true;
        }
    };

    bool prev_scissor_set = false;
    gfx::Viewport prev_scissor{};
    for (size_t k = 0; k < n; ) {
        const OpaqueForwardAddEntry& e0 = entry_at(k);
        size_t run_end = k + 1;
        while (run_end < n && same_run(e0, entry_at(run_end))) ++run_end;

        if (e0.has_scissor) {
            if (!prev_scissor_set || prev_scissor.x != e0.scissor.x || prev_scissor.y != e0.scissor.y ||
                prev_scissor.width != e0.scissor.width || prev_scissor.height != e0.scissor.height) {
                dev->set_scissor(e0.scissor);
                prev_scissor = e0.scissor;
                prev_scissor_set = true;
            }
            g_light_scissor_active = true;
        } else {
            g_light_scissor_active = false;
        }
        g_lit_block = e0.light_block;

        const size_t run_len = run_end - k;
        if (run_len < 2 || (!dev_instancing && !dev_dyn_batch)) {
            RunFastState rf;
            for (size_t i = k; i < run_end; ++i) draw_single_in_run(entry_at(i), rf);
            k = run_end;
            continue;
        }
        uint8_t bstate = e0.add_pc->fwdadd_batch_state;
        if (bstate == 0) {
            const SubShader* sub0 = e0.sd ? e0.sd->active() : nullptr;
            const bool ok = sub0 && !subshader_disables_batching(*sub0) && e0.add_pc->vs && e0.add_pc->ps &&
                            programs_allow_batching(e0.vs, e0.ps) && !vs_reads_flip(e0.add_pc->vs) &&
                            !ps_reads_object_transform(*e0.add_pc->ps, *e0.ps);
            if (!ok) {
                bstate = 1;
            } else {
                bstate = ((instance_inputs(*e0.vs) & kInstanceRows) != 0) ? 3 : 2;
            }
            e0.add_pc->fwdadd_batch_state = bstate;
        }
        const bool can_inst = dev_instancing && (bstate == 3);
        const bool can_cpu = dev_dyn_batch && (bstate >= 2);
        if (!can_inst && !can_cpu) {
            RunFastState rf;
            for (size_t i = k; i < run_end; ++i) draw_single_in_run(entry_at(i), rf);
            k = run_end;
            continue;
        }
        // Fast path for run_len == 2 when only GPU instancing is active: avoid run_consumed / inst_ht overhead.
        if (run_len == 2 && can_inst && !can_cpu) {
            const auto& e1 = entry_at(k + 1);
            auto& g0 = b.geometry[e0.geometry];
            const auto& g1 = b.geometry[e1.geometry];
            if (!g0.can_inst_item || !g1.can_inst_item || !opaque_fwdadd_same_inst_geometry(g0, g1)) {
                RunFastState rf;
                draw_single_in_run(e0, rf);
                draw_single_in_run(e1, rf);
                k = run_end;
                continue;
            }
        }
        run_consumed.assign(run_len, 0);

        // 1. CPU dynamic batching for small rigid meshes (dic > 0): merges mixed meshes (e.g. ShutterA/B/C/D)
        //    and negative-determinant mirrored meshes into 1 draw per layout. If all CPU-eligible entries share
        //    a single positive-det mesh and GPU instancing is available, defer them to step 2 (0 CPU transforms).
        if (can_cpu) {
            cpu_indices.clear();
            bool all_same_pos_mesh = true;
            Mesh* first_cpu_mesh = nullptr;
            int first_cpu_sub = -1;
            for (size_t r = 0; r < run_len; ++r) {
                const auto& g = b.geometry[entry_at(k + r).geometry];
                if (!g.can_cpu_item) continue;
                cpu_indices.push_back(r);
                if (!first_cpu_mesh) {
                    first_cpu_mesh = g.rigid_mesh;
                    first_cpu_sub = g.rigid_submesh;
                } else if (g.rigid_mesh != first_cpu_mesh || g.rigid_submesh != first_cpu_sub) {
                    all_same_pos_mesh = false;
                }
                if (g.affine_neg_det) all_same_pos_mesh = false;
            }
            bool prefer_gpu_inst = false;
            if (can_inst && all_same_pos_mesh && cpu_indices.size() >= 2) {
                const auto& g0 = b.geometry[entry_at(k + cpu_indices[0]).geometry];
                prefer_gpu_inst = g0.can_inst_item;
            }
            if (!prefer_gpu_inst && cpu_indices.size() >= 2) {
                constexpr uint32_t kMaxVerts = 8192;
                constexpr uint32_t kMaxIndices = 65535;
                const uint8_t need_nt_mask = uint8_t((e0.add_pc->vs_channel_mask >> 1) & 3u);
                for (size_t ci = 0; ci < cpu_indices.size(); ++ci) {
                    const size_t r0 = cpu_indices[ci];
                    if (run_consumed[r0]) continue;
                    const auto& g0 = b.geometry[entry_at(k + r0).geometry];
                    Mesh* m0 = g0.rigid_mesh;
                    const uint32_t vc0 = uint32_t(m0->vertex_count());
                    const uint32_t ic0 = m0->dynamic_batch_index_count();
                    cpu_items.clear();
                    batch_r.clear();
                    cpu_items.push_back({m0, g0.world, g0.affine_neg_det});
                    batch_r.push_back(r0);
                    uint32_t tot_v = vc0, tot_i = ic0;
                    for (size_t cj = ci + 1; cj < cpu_indices.size(); ++cj) {
                        const size_t rj = cpu_indices[cj];
                        if (run_consumed[rj]) continue;
                        const auto& gj = b.geometry[entry_at(k + rj).geometry];
                        Mesh* mj = gj.rigid_mesh;
                        if (!opaque_fwdadd_same_mesh_layout(m0, mj)) continue;
                        const uint32_t vcj = uint32_t(mj->vertex_count());
                        const uint32_t icj = mj->dynamic_batch_index_count();
                        if (tot_v + vcj > kMaxVerts || tot_i + icj > kMaxIndices) continue;
                        cpu_items.push_back({mj, gj.world, gj.affine_neg_det});
                        batch_r.push_back(rj);
                        tot_v += vcj;
                        tot_i += icj;
                    }
                    if (cpu_items.size() < 2) continue;
                    MeshCall mc;
                    if (!build_dynamic_mesh_batch_3d(cpu_items.data(), cpu_items.size(), tot_v, tot_i, mc,
                                                     allow_rollover))
                        continue;
                    std::optional<NormalFallback> fallback;
                    const gfx::DrawCall& c = with_default_normals(mc.call, fallback, need_nt_mask);
                    execute_pass_draw_plan_runs(dev, e0.material, *e0.sd, *e0.add_pass, *e0.add_pc,
                                                DrawPlanKind::Direct, nullptr, Matrix4::identity(), c, true, nullptr,
                                                nullptr, 0, &cur_cam);
                    render_counters().batches++;
                    render_counters().batched_draws += cpu_items.size();
                    for (size_t r : batch_r) run_consumed[r] = 1;
                }
            }
        }

        // 2. O(run_len) GPU instancing for remaining identical-mesh positive-det entries (0 CPU transforms),
        //    preserving exact first-appearance group order and ascending member order within each group.
        if (can_inst) {
            inst_groups.clear();
            inst_nodes.clear();
            size_t need_cap = 32;
            while (need_cap < run_len * 2) need_cap <<= 1;
            if (inst_ht.size() < need_cap) {
                inst_ht.assign(need_cap, InstSlot{});
                inst_ht_gen = 1;
            } else if (++inst_ht_gen == 0) {
                std::fill(inst_ht.begin(), inst_ht.end(), InstSlot{});
                inst_ht_gen = 1;
            }
            const size_t ht_mask = inst_ht.size() - 1;
            bool any_inst_multi = false;
            for (size_t r = 0; r < run_len; ++r) {
                if (run_consumed[r]) continue;
                const uint32_t gidx = entry_at(k + r).geometry;
                const auto& g = b.geometry[gidx];
                if (!g.can_inst_item) continue;
                size_t slot = size_t(g.inst_key ^ (g.inst_key >> 33)) & ht_mask;
                uint32_t gid = UINT32_MAX;
                for (;;) {
                    InstSlot& hs = inst_ht[slot];
                    if (hs.gen != inst_ht_gen) {
                        gid = uint32_t(inst_groups.size());
                        inst_groups.push_back({gidx, -1, -1, 0});
                        hs = {inst_ht_gen, gid};
                        break;
                    }
                    if (opaque_fwdadd_same_inst_geometry(b.geometry[inst_groups[hs.gid].rep_geom], g)) {
                        gid = hs.gid;
                        break;
                    }
                    slot = (slot + 1) & ht_mask;
                }
                const int32_t ni = int32_t(inst_nodes.size());
                inst_nodes.push_back({uint32_t(r), -1});
                InstGroup& grp = inst_groups[gid];
                if (grp.tail < 0) {
                    grp.head = grp.tail = ni;
                } else {
                    inst_nodes[size_t(grp.tail)].next = ni;
                    grp.tail = ni;
                }
                if (++grp.count >= 2) any_inst_multi = true;
            }
            if (any_inst_multi) {
                for (const InstGroup& grp : inst_groups) {
                    if (grp.count < 2) continue;
                    auto& g0 = b.geometry[grp.rep_geom];
                    if (!g0.borrowed_attribs && g0.call.attrib_count) g0.call.attribs = b.attribs.data() + g0.attrib_first;
                    const uint32_t max_inst = g0.max_inst;
                    inst_rows.clear();
                    inst_r.clear();
                    for (int32_t ni = grp.head; ni >= 0; ni = inst_nodes[size_t(ni)].next) {
                        const size_t s = inst_nodes[size_t(ni)].r;
                        const auto& gs = b.geometry[entry_at(k + s).geometry];
                        inst_rows.push_back(InstanceRows::from_world(gs.world));
                        inst_r.push_back(s);
                    }
                    for (size_t off_i = 0; off_i + 1 < inst_rows.size(); ) {
                        const size_t chunk = std::min<size_t>(inst_rows.size() - off_i, max_inst);
                        if (chunk < 2) break;
                        const size_t voff = ring_write(gfx::BufferKind::Vertex, inst_rows.data() + off_i,
                                                       chunk * sizeof(InstanceRows), allow_rollover);
                        if (voff == SIZE_MAX || !g_ring[int(gfx::BufferKind::Vertex)].buf) break;
                        gfx::DrawCall ic = g0.call;
                        gfx::VertexAttrib attrs[16];
                        bind_instances(ic, attrs, g_ring[int(gfx::BufferKind::Vertex)].buf.get(), uint32_t(voff),
                                       uint32_t(chunk), false);
                        execute_pass_draw_plan_runs(dev, e0.material, *e0.sd, *e0.add_pass, *e0.add_pc,
                                                    DrawPlanKind::Direct, nullptr, Matrix4::identity(), ic, true,
                                                    nullptr, nullptr, 0, &cur_cam);
                        render_counters().batches++;
                        render_counters().batched_draws += chunk;
                        for (size_t ci = 0; ci < chunk; ++ci) run_consumed[inst_r[off_i + ci]] = 1;
                        off_i += chunk;
                    }
                }
            }
        }

        // 3. Emit any remaining unmerged entries directly (reusing run-invariant state after the first).
        RunFastState rf;
        for (size_t r = 0; r < run_len; ++r) {
            if (!run_consumed[r]) draw_single_in_run(entry_at(k + r), rf);
        }
        k = run_end;
    }
    g_light_scissor_active = false;
    g_lit_block = nullptr;
    b.clear();
}

ScopedOpaqueForwardAddBatch::ScopedOpaqueForwardAddBatch(bool enable) : saved_active(g_opaque_fwdadd_defer_active) {
    if (g_opaque_fwdadd_has_pending) flush_opaque_forward_add();
    g_opaque_fwdadd_defer_active = enable;
}

void ScopedOpaqueForwardAddBatch::set_active(bool enable) {
    if (g_opaque_fwdadd_defer_active == enable) return;
    if (!enable && g_opaque_fwdadd_has_pending) flush_opaque_forward_add();
    g_opaque_fwdadd_defer_active = enable;
}

ScopedOpaqueForwardAddBatch::~ScopedOpaqueForwardAddBatch() {
    if (g_opaque_fwdadd_has_pending) flush_opaque_forward_add();
    g_opaque_fwdadd_defer_active = saved_active;
}

}  // namespace detail

namespace {

bool blend_is_zero_rgba_noop(const gfx::BlendState& b) {
    // For a fragment output of (0, 0, 0, 0), blending leaves dst bit-identical iff every written channel uses
    // Add (0), a src factor in {Zero(0), One(1), SrcAlpha(5)} (multiplying 0 by a finite non-dst factor), and
    // a dst factor in {One(1), OneMinusSrcColor(6), OneMinusSrcAlpha(10)} (evaluating to 1 for src == 0).
    auto src_zero_ok = [](uint8_t f) { return f == 0 || f == 1 || f == 5; };
    auto dst_id_ok = [](uint8_t f) { return f == 1 || f == 6 || f == 10; };
    if (b.write_mask & 14) {
        if (b.op != 0 || !src_zero_ok(b.src) || !dst_id_ok(b.dst)) return false;
    }
    if (b.write_mask & 1) {
        if (b.op_alpha != 0 || !src_zero_ok(b.src_alpha) || !dst_id_ok(b.dst_alpha)) return false;
    }
    return true;
}

bool stencil_state_writes(const gfx::StencilState& s) {
    if (!s.enabled || s.write_mask == 0) return false;
    auto face_writes = [](const gfx::StencilFace& f) {
        return f.pass != 0 || f.fail != 0 || f.zfail != 0;
    };
    return face_writes(s.front) || face_writes(s.back);
}

bool pipeline_state_is_zero_rgba_noop(const gfx::PipelineState& st, const gfx::Program* ps) {
    if (st.zwrite) return false;
    if (stencil_state_writes(st.stencil)) return false;
    return blend_is_zero_rgba_noop(gfx::draw_blend(ps, st.blend));
}

constexpr float kMaxZeroAlphaColorChannel = 128.0f;

inline bool zero_alpha_color_bounded(float v) {
    return std::isfinite(v) && std::fabs(v) <= kMaxZeroAlphaColorChannel;
}

}  // namespace

bool material_allows_zero_alpha_sprite_cull(const Material* mat) {
    if (!mat || mat->is_destroyed() || !mat->shader || mat->shader->is_destroyed() || !mat->shader->data) return false;
    const ShaderData& sd = *mat->shader->data;
    if (sd.name != "Sprites/Default") return false;
#ifndef __vita__
    // On PC the device executes shipped DXBC rather than builtin_cg.cpp: require provenance from Unity's
    // built-in resource files so a custom shader asset named "Sprites/Default" is never trusted by name alone.
    if (!sd.from_unity_builtin_resources) return false;
#endif
    const SubShader* sub = sd.active();
    if (!sub) return false;
    const Material::PassCache* pc = resolve_material_pass_cache(mat, sd, sub, nullptr, true, false);
    if (!pc || !pc->valid_single_pass || pc->lit_base || pc->grab_pass_index >= 0 || pc->single_pass_index != 0 ||
        !pc->vs || !pc->ps || !pc->programs.vs || !pc->programs.ps || pc->programs.ps->blend_override)
        return false;
    // Verify the resolved pair's cached Cg provenance is Radical's built-in unlit Sprites/Default (O(1), no registry scan).
    const CgProgram* cg = pc->programs.cg;
    if (!cg || cg->game || !cg->zero_alpha_sprite_cull || cg->pass != 0 || pc->vs->key.pass != 0 ||
        pc->ps->key.pass != 0 || cg->shader != pc->vs->key.shader || cg->shader != pc->ps->key.shader)
        return false;
#ifdef __vita__
    if (!pc->programs.vs_cg || !pc->programs.ps_cg) return false;
#endif
    // Require non-empty VS input reflection confirming vertex COLOR0 is actually consumed.
    if (pc->programs.vs->inputs.empty()) return false;
    bool reads_color = false;
    for (const gfx::ProgramInput& in : pc->programs.vs->inputs) {
        if (in.semantic == gfx::Semantic::Color && in.index == 0) {
            reads_color = true;
            break;
        }
    }
    if (!reads_color) return false;
    // Bound _Color components to |v| <= 128 so color.rgb * _Color.rgb <= 16384 < 65504 (safe in both FP16
    // on SGX543 and FP32 on D3D11, eliminating any possibility of Inf * 0 = NaN).
    static const int32_t kColorProp = property_id("_Color");
    const PropValue* col_v = mat->props.find(kColorProp);
    if (!col_v) col_v = global_properties().find(kColorProp);
    if (col_v) {
        if (col_v->type() == PropValue::Type::Vector) {
            float v[4];
            col_v->copy_vec4(v);
            if (!zero_alpha_color_bounded(v[0]) || !zero_alpha_color_bounded(v[1]) ||
                !zero_alpha_color_bounded(v[2]) || !zero_alpha_color_bounded(v[3]))
                return false;
        } else if (col_v->type() == PropValue::Type::Float) {
            if (!zero_alpha_color_bounded(col_v->as_float())) return false;
        } else {
            return false;
        }
    } else if (const ShaderProperty* sp = sd.property(kColorProp)) {
        if (!zero_alpha_color_bounded(sp->def[0]) || !zero_alpha_color_bounded(sp->def[1]) ||
            !zero_alpha_color_bounded(sp->def[2]) || !zero_alpha_color_bounded(sp->def[3]))
            return false;
    }
    const Props state_props{&plain_sprite_ids().state_sheet, &mat->props, &sd, nullptr};
    gfx::PipelineState st = resolve_state(sub->passes[size_t(pc->single_pass_index)].state, state_props, false);
    apply_engine_stencil(st, g_stencil_override, g_reserved_stencil_bits);
    return pipeline_state_is_zero_rgba_noop(st, pc->programs.ps);
}

bool material_allows_onepass_lit_sprite_batching(const Material* mat, OnePassLightMode& out_mode) {
    out_mode = OnePassLightMode::Off;
    if (!batching_enabled() || !sprite_onepass_lights_enabled() || !mat || mat->is_destroyed() || !mat->shader ||
        mat->shader->is_destroyed() || !mat->shader->data)
        return false;
    const ShaderData& sd = *mat->shader->data;
    const SubShader* sub = sd.active();
    if (!sub) return false;
    const Material::PassCache* pc = resolve_material_pass_cache(mat, sd, sub, nullptr, true, false);
    if (!pc || !pc->valid_single_pass || !pc->lit_base || pc->grab_pass_index >= 0) return false;
    if (!lighting_matters(pc->light_reads)) return false;
    Material::LitPasses& lp = lit_passes(mat, sd, sub, pc->single_pass_index);
    out_mode = resolve_lit_onepass(lp, mat, sd, sub);
    return lp.allows_lit_sprite_batch && out_mode != OnePassLightMode::Off;
}

bool submit_draw_call(Material* material, const PropertySheet* override_props,
                      const std::vector<std::string>* extra_keywords, const Matrix4& world, bool camera_pass_only,
                      const gfx::DrawCall& call) {
    sync_deferred_blit_for_draw();
    flush_opaque_forward_add_fast();
    flush_legacy_prepass_fast();
    gfx::Device* dev = device();
    if (!dev || !material || material->is_destroyed() || !material->shader || material->shader->is_destroyed() ||
        !material->shader->data || call.index_count == 0)
        return false;
    const ShaderData& sd = *material->shader->data;
    const SubShader* sub = sd.active();
    if (!sub) return false;
    if (Material::PassCache* pc =
            resolve_material_pass_cache(material, sd, sub, extra_keywords, camera_pass_only, false);
        pc && pc->valid_single_pass) {
        if (pc->grab_pass_index >= 0) grab(sub->passes[size_t(pc->grab_pass_index)]);
        if (pc->lit_base) {
            const bool plan = draw_plan_enabled();
            const bool has_ovr = override_props && !override_props->all().empty();
            Props props{override_props, &material->props, &sd, nullptr};
            DrawEnv env = plan ? DrawEnv{} : make_env(world);
            bool drew = false;
            draw_lit(material, sd, sub, *pc, call,
                     [&](const ShaderPass& pass, Material::PassCache& lpc, const gfx::DrawCall& c) {
                         if (!lpc.programs.vs || !lpc.programs.ps) return;
                         if (plan) {
                             if (has_ovr)
                                 drew |= execute_pass_draw_plan_runs_with_overrides(
                                     dev, material, sd, pass, lpc, override_props, world, c);
                             else
                                 drew |= execute_pass_draw_plan(dev, material, sd, pass, lpc, DrawPlanKind::Direct,
                                                                nullptr, world, c);
                         } else {
                             drew |= draw_pass_resolved(dev, pass, *lpc.vs, *lpc.ps, lpc.programs, props, env, c);
                         }
                     });
            return drew;
        }
        if (pc->programs.vs && pc->programs.ps) {
            if (draw_plan_enabled()) {
                const ShaderPass& pass = sub->passes[size_t(pc->single_pass_index)];
                if (override_props && !override_props->all().empty()) {
                    return execute_pass_draw_plan_runs_with_overrides(dev, material, sd, pass, *pc, override_props,
                                                                      world, call);
                }
                return execute_pass_draw_plan(dev, material, sd, pass, *pc, DrawPlanKind::Direct, nullptr, world, call);
            }
            Props props{override_props, &material->props, &sd, nullptr};
            DrawEnv env = make_env(world);
            return draw_pass_resolved(dev, sub->passes[size_t(pc->single_pass_index)], *pc->vs, *pc->ps, pc->programs,
                                      props, env, call);
        }
        return false;
    }
    Props props{override_props, &material->props, &sd, nullptr};
    DrawEnv env = make_env(world);
    const std::vector<std::string>* kws = merge_keywords(material->keywords, extra_keywords);
    bool drew = false;
    for (const ShaderPass& pass : sub->passes) {
        if (camera_pass_only && !pass_drawn_by_camera(pass)) continue;
        if (camera_pass_only && light_mode_of(pass) == LightMode::ForwardBase) {
            drew |= draw_pass_lit(material, sd, *sub, pass, props, *kws, env, call);
            continue;
        }
        drew |= draw_pass(sd, pass, props, *kws, env, call);
    }
    return drew;
}

bool submit_plain_sprite_draw(Material* material, Texture* main_tex, const Matrix4& world, const gfx::DrawCall& call,
                              bool world_is_identity, detail::TransformWorldCache* tcache, uint32_t world_idx) {
    static_assert(detail::TransformWorldCache::kInvalid == 0xffffffffu);
    sync_deferred_blit_for_draw();
    flush_opaque_forward_add_fast();
    gfx::Device* dev = device();
    if (!dev || !material || material->is_destroyed() || !material->shader || material->shader->is_destroyed() ||
        !material->shader->data || call.index_count == 0)
        return false;
    const ShaderData& sd = *material->shader->data;
    const SubShader* sub = sd.active();
    if (!sub) return false;
    if (draw_plan_enabled()) {
        if (Material::PassCache* pc = resolve_material_pass_cache(material, sd, sub, nullptr, true, false);
            pc && pc->valid_single_pass) {
            if (pc->grab_pass_index >= 0) grab(sub->passes[size_t(pc->grab_pass_index)]);
            const CamEnv& cur_cam = current_cam_env();
            DrawMatrixScratch scratch;
            scratch.tcache = world_is_identity ? nullptr : tcache;
            scratch.world_idx = world_is_identity ? detail::TransformWorldCache::kInvalid : world_idx;
            if (pc->lit_base) {
                SpriteSpotDraw spot{world, main_tex, &scratch};
                const bool narrow = !world_is_identity && sprite_spot_scissor_enabled() && light_scissor_enabled();
                draw_lit(material, sd, sub, *pc, call,
                         [&](const ShaderPass& pass, Material::PassCache& lpc, const gfx::DrawCall& c) {
                             execute_pass_draw_plan_runs(dev, material, sd, pass, lpc, DrawPlanKind::PlainSprite,
                                                         main_tex, world, c, world_is_identity, &scratch, nullptr, 0,
                                                         &cur_cam);
                         },
                         narrow ? &spot : nullptr, &cur_cam);
                return true;
            }
            if (pc->programs.vs && pc->programs.ps) {
                execute_pass_draw_plan_runs(dev, material, sd, sub->passes[size_t(pc->single_pass_index)], *pc,
                                            DrawPlanKind::PlainSprite, main_tex, world, call, world_is_identity,
                                            &scratch, nullptr, 0, &cur_cam);
            }
            return true;
        }
    }
    static PropertySheet plain_overrides;
    static bool plain_ready = false;
    if (!plain_ready) {
        plain_ready = true;
        const PlainSpriteIds& sids = plain_sprite_ids();
        const float one[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        plain_overrides.set_texture(sids.main_tex, nullptr);
        plain_overrides.set_float(sids.enable_ext_alpha, 0.0f);
        plain_overrides.set_vector(sids.renderer_color, one);
        plain_overrides.set_vector(sids.flip, one);
    }
    plain_overrides.set_texture(plain_sprite_ids().main_tex, main_tex);
    const bool ok = submit_draw_call(material, &plain_overrides, nullptr, world, true, call);
    plain_overrides.set_texture(plain_sprite_ids().main_tex, nullptr);
    return ok;
}

bool submit_sprite_draw_with_overrides(Material* material, Texture* main_tex, Texture* alpha_tex,
                                       const SpriteSecondaryTexRef* sec_tex, size_t sec_count,
                                       const PropertySheet* mpb, const Matrix4& world, const gfx::DrawCall& call,
                                       bool world_is_identity, detail::TransformWorldCache* tcache,
                                       uint32_t world_idx) {
    sync_deferred_blit_for_draw();
    flush_opaque_forward_add_fast();
    gfx::Device* dev = device();
    if (!dev || !material || material->is_destroyed() || !material->shader || material->shader->is_destroyed() ||
        !material->shader->data || call.index_count == 0)
        return false;
    const ShaderData& sd = *material->shader->data;
    const SubShader* sub = sd.active();
    if (!sub) return false;
    if (draw_plan_enabled()) {
        if (Material::PassCache* pc = resolve_material_pass_cache(material, sd, sub, nullptr, true, false);
            pc && pc->valid_single_pass) {
            if (pc->grab_pass_index >= 0) grab(sub->passes[size_t(pc->grab_pass_index)]);
            const CamEnv& cur_cam = current_cam_env();
            DrawMatrixScratch scratch;
            scratch.tcache = world_is_identity ? nullptr : tcache;
            scratch.world_idx = world_is_identity ? detail::TransformWorldCache::kInvalid : world_idx;
            if (pc->lit_base) {
                draw_lit(material, sd, sub, *pc, call,
                         [&](const ShaderPass& pass, Material::PassCache& lpc, const gfx::DrawCall& c) {
                             execute_pass_draw_plan_with_sprite_overrides(dev, material, sd, pass, lpc, main_tex,
                                                                          alpha_tex, sec_tex, sec_count, mpb, world, c,
                                                                          world_is_identity, &scratch, &cur_cam);
                         },
                         nullptr, &cur_cam);
                return true;
            }
            if (pc->programs.vs && pc->programs.ps) {
                execute_pass_draw_plan_with_sprite_overrides(dev, material, sd, sub->passes[size_t(pc->single_pass_index)],
                                                             *pc, main_tex, alpha_tex, sec_tex, sec_count, mpb, world,
                                                             call, world_is_identity, &scratch, &cur_cam);
            }
            return true;
        }
    }
    static PropertySheet fallback_overrides;
    build_sprite_override_sheet(fallback_overrides, main_tex, alpha_tex, sec_tex, sec_count, mpb);
    const bool ok = submit_draw_call(material, &fallback_overrides, nullptr, world, true, call);
    fallback_overrides.clear();
    return ok;
}

bool submit_plain_particle_draw(Material* material, Texture* override_tex, const gfx::DrawCall& call) {
    sync_deferred_blit_for_draw();
    flush_opaque_forward_add_fast();
    flush_legacy_prepass_fast();
    gfx::Device* dev = device();
    if (!dev || !material || material->is_destroyed() || !material->shader || material->shader->is_destroyed() ||
        !material->shader->data || call.index_count == 0)
        return false;
    const ShaderData& sd = *material->shader->data;
    const SubShader* sub = sd.active();
    if (!sub) return false;
    if (draw_plan_enabled()) {
        if (Material::PassCache* pc = resolve_material_pass_cache(material, sd, sub, nullptr, true, false);
            pc && pc->valid_single_pass) {
            if (pc->grab_pass_index >= 0) grab(sub->passes[size_t(pc->grab_pass_index)]);
            const DrawPlanKind kind = override_tex ? DrawPlanKind::PlainParticleTex : DrawPlanKind::PlainParticle;
            if (pc->lit_base) {
                draw_lit(material, sd, sub, *pc, call,
                         [&](const ShaderPass& pass, Material::PassCache& lpc, const gfx::DrawCall& c) {
                             execute_pass_draw_plan(dev, material, sd, pass, lpc, kind, override_tex,
                                                    Matrix4::identity(), c, true);
                         });
                return true;
            }
            if (pc->programs.vs && pc->programs.ps) {
                execute_pass_draw_plan(dev, material, sd, sub->passes[size_t(pc->single_pass_index)], *pc, kind,
                                       override_tex, Matrix4::identity(), call, true);
            }
            return true;
        }
    }
    const PlainSpriteIds& sids = plain_sprite_ids();
    const bool need_rc = !material->props.find(sids.renderer_color);
    const bool need_fl = !material->props.find(sids.flip);
    static PropertySheet plain_no_tex;
    static bool plain_no_tex_ready = false;
    static PropertySheet plain_with_tex;
    static bool plain_with_tex_ready = false;
    static PropertySheet overrides;
    const PropertySheet* override_ptr = nullptr;
    bool clear_tex_slot = false;
    if (need_rc && need_fl) {
        if (!override_tex) {
            if (!plain_no_tex_ready) {
                plain_no_tex_ready = true;
                const float one[4] = {1.0f, 1.0f, 1.0f, 1.0f};
                plain_no_tex.set_vector(sids.renderer_color, one);
                plain_no_tex.set_vector(sids.flip, one);
            }
            override_ptr = &plain_no_tex;
        } else {
            if (!plain_with_tex_ready) {
                plain_with_tex_ready = true;
                const float one[4] = {1.0f, 1.0f, 1.0f, 1.0f};
                plain_with_tex.set_texture(sids.main_tex, nullptr);
                plain_with_tex.set_vector(sids.renderer_color, one);
                plain_with_tex.set_vector(sids.flip, one);
            }
            plain_with_tex.set_texture(sids.main_tex, override_tex);
            override_ptr = &plain_with_tex;
            clear_tex_slot = true;
        }
    } else if (override_tex || need_rc || need_fl) {
        overrides.clear();
        if (override_tex) overrides.set_texture(sids.main_tex, override_tex);
        const float one[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        if (need_rc) overrides.set_vector(sids.renderer_color, one);
        if (need_fl) overrides.set_vector(sids.flip, one);
        override_ptr = &overrides;
    }
    const bool ok = submit_draw_call(material, override_ptr, nullptr, Matrix4::identity(), true, call);
    if (clear_tex_slot) plain_with_tex.set_texture(sids.main_tex, nullptr);
    return ok;
}

bool material_has_drawable_pass(Material* material, bool camera_pass_only,
                                const std::vector<std::string>* extra_keywords) {
    gfx::Device* dev = device();
    if (!dev || !material || material->is_destroyed() || !material->shader || material->shader->is_destroyed() ||
        !material->shader->data)
        return false;
    const ShaderData& sd = *material->shader->data;
    const SubShader* sub = sd.active();
    if (!sub) return false;
    auto pass_has_program = [&](const ShaderPass& p, const std::vector<std::string>& kw,
                                bool spot_cookie = false) -> bool {
        const ProgramVariant* vs = select_variant(sd, p.vs, kw);
        const ProgramVariant* ps = select_variant(sd, p.ps, kw);
        if (!vs || !ps) return false;
        const PairPrograms pp = pair_programs(*vs, *ps, spot_cookie);
        return pp.vs != nullptr && pp.ps != nullptr;
    };
    auto scan_passes = [&]() -> bool {
        const std::vector<std::string>* kws = merge_keywords(material->keywords, extra_keywords);
        for (const ShaderPass& pass : sub->passes) {
            if (camera_pass_only && !pass_drawn_by_camera(pass)) continue;
            if (pass.type == 2) {
                if (dev->grabs()) return true;
                continue;
            }
            if (pass.type != 0) continue;
            if (pass_has_program(pass, *kws)) return true;
            if (camera_pass_only && light_mode_of(pass) == LightMode::ForwardBase) {
                // draw_pass_lit() runs ForwardBase lit variants (DIRECTIONAL / VERTEXLIGHT_ON) and
                // independently emits the subshader's ForwardAdd pass even when ForwardBase itself
                // lacks a compiled stage or variant.
                std::vector<std::string> lit_kw;
                for (bool vl : {false, true}) {
                    lit_kw.assign(kws->begin(), kws->end());
                    add_base_keywords(lit_kw, vl);
                    if (pass_has_program(pass, lit_kw)) return true;
                }
                if (const ShaderPass* add = add_pass_of(*sub)) {
                    for (int k = 0; k < int(AddKind::Count); ++k) {
                        lit_kw.assign(kws->begin(), kws->end());
                        append_add_keywords(lit_kw, AddKind(k));
                        if (pass_has_program(*add, lit_kw, k == int(AddKind::SpotCookie))) return true;
                    }
                }
            }
        }
        return false;
    };
    Material::PassCache* pc = resolve_material_pass_cache(material, sd, sub, extra_keywords, camera_pass_only, false);
    if (pc) {
        if (!pc->drawable_pass_checked) {
            pc->drawable_pass_checked = true;
            if (pc->valid_single_pass) {
                bool ok = (pc->grab_pass_index >= 0) || (pc->programs.vs != nullptr && pc->programs.ps != nullptr);
                if (!ok && pc->lit_base) {
                    Material::LitPasses& lp = lit_passes(material, sd, sub, pc->single_pass_index);
                    for (int ei = 0; ei < Material::LitPasses::kEntries; ++ei) {
                        if (lit_entry(lp, material, sd, sub, ei) != nullptr) {
                            ok = true;
                            break;
                        }
                    }
                }
                pc->has_drawable_pass = ok;
            } else {
                pc->has_drawable_pass = scan_passes();
            }
        }
        return pc->has_drawable_pass;
    }
    return scan_passes();
}
namespace {

void record_global_dep(CachedDrawBinding& b, int32_t prop_id, const Props& props) {
    if (prop_id < 0) return;
    // If override_props or material->props supplies this property, global_properties() is shadowed.
    if (props.mpb && props.mpb->find(prop_id)) return;
    if (props.material && props.material->find(prop_id)) return;
    for (const auto& existing : b.global_deps) {
        if (existing.prop == prop_id) return;
    }
    CachedDrawBinding::GlobalDep dep;
    dep.prop = prop_id;
    if (const PropValue* gv = global_properties().find(prop_id)) {
        dep.present = true;
        dep.value = *gv;
    } else {
        dep.present = false;
    }
    b.global_deps.push_back(std::move(dep));
}

bool global_dep_matches(const CachedDrawBinding::GlobalDep& dep) {
    const PropertySheet& gp = global_properties();
    const uint64_t lver = gp.layout_version();
    const PropValue* gv = nullptr;
    if (dep.layout_ver == lver) {
        const auto& all = gp.all();
        if (dep.cached_slot < all.size()) gv = &all[dep.cached_slot].second;
    } else {
        const size_t idx = gp.find_index(dep.prop);
        dep.layout_ver = lver;
        if (idx != SIZE_MAX) {
            dep.cached_slot = uint32_t(idx);
            gv = &gp.all()[idx].second;
        } else {
            dep.cached_slot = UINT32_MAX;
        }
    }
    if (!dep.present) return gv == nullptr;
    if (!gv) return false;
    if (dep.value.type() == PropValue::Type::Float && gv->type() == PropValue::Type::Float) {
        return float_bits_equal(gv->as_float(), dep.value.as_float());
    }
    return gv->bit_equals(dep.value);
}

void record_pass_state_global_deps(CachedDrawBinding& b, const PassState& s, const Props& props) {
    for_each_pass_state_value(s, [&](const StateValue& sv) {
        if (sv.prop >= 0) record_global_dep(b, sv.prop, props);
    });
}

inline bool stencil_face_equal(const gfx::StencilFace& a, const gfx::StencilFace& b) {
    return a.comp == b.comp && a.pass == b.pass && a.fail == b.fail && a.zfail == b.zfail;
}

inline bool stencil_state_equal(const gfx::StencilState& a, const gfx::StencilState& b) {
    return a.enabled == b.enabled && a.ref == b.ref && a.read_mask == b.read_mask && a.write_mask == b.write_mask &&
           stencil_face_equal(a.front, b.front) && stencil_face_equal(a.back, b.back);
}

inline bool stencil_override_equal(const StencilOverride& a, const StencilOverride& b) {
    return a.color_off == b.color_off && a.depth_off == b.depth_off && stencil_state_equal(a.stencil, b.stencil);
}

}  // namespace

bool cached_draw_binding_ready(const CachedDrawBinding& b, const Material* material,
                               const std::vector<std::string>* extra_keywords, bool camera_pass_only) {
    if (!b.valid) return false;
    const bool has_override = (g_stencil_override != nullptr);
    if (b.has_stencil_override != has_override) return false;
    if (has_override && !stencil_override_equal(b.stencil_override, *g_stencil_override)) return false;
    gfx::Device* dev = device();
    if (!dev || !material || material->is_destroyed() || !material->shader || material->shader->is_destroyed() ||
        !material->shader->data)
        return false;
    const size_t extra_n = extra_keywords ? extra_keywords->size() : 0;
    if (extra_n > 1) return false;
    const ShaderData& sd = *material->shader->data;
    const SubShader* sub = sd.active();
    if (!sub) return false;
    if (b.dev != dev || b.mat != material || b.shader_id != material->shader->instance_id || b.sd != &sd ||
        b.sub != sub || b.global_kw_gen != global_keywords_generation() || b.mat_kw_ver != material->keywords_version ||
        b.mat_kw_count != material->keywords.size() || b.camera_pass_only != camera_pass_only ||
        b.has_extra_kw != (extra_n == 1) || (extra_n == 1 && b.extra_kw != (*extra_keywords)[0]) ||
        b.mat_props_ver != material->props.version() || b.into_texture != g_target_is_texture ||
        b.reserved_stencil != g_reserved_stencil_bits) {
        return false;
    }
    const uint64_t gp_ver = global_properties().version();
    if (b.global_props_ver != gp_ver) {
        for (const auto& gd : b.global_deps) {
            if (!global_dep_matches(gd)) return false;
        }
        b.global_props_ver = gp_ver;
    }
    const uint64_t ts_gen = texture_state_generation();
    if (b.tex_state_gen != ts_gen) {
        for (const auto& ts : b.textures) {
            if (ts.tex && ts.tex->is_destroyed()) return false;
        }
        for (const auto& td : b.texel_deps) {
            if (td.tex && td.tex->is_destroyed()) return false;
            int iw = 4, ih = 4;
            if (td.tex) td.tex->sampled_size(iw, ih);
            if (iw != td.width || ih != td.height) return false;
        }
        b.tex_state_gen = ts_gen;
    }
    return true;
}

bool check_and_update_render_env_key(RenderEnvKey& key) {
    if (key.valid && key.target_w == g_target_w && key.target_h == g_target_h &&
        key.into_texture == g_target_is_texture && key.view.bit_equals(g_gl.view) &&
        key.proj.bit_equals(g_gl.proj)) {
        return true;
    }
    key.view = g_gl.view;
    key.proj = g_gl.proj;
    key.target_w = g_target_w;
    key.target_h = g_target_h;
    key.into_texture = g_target_is_texture;
    key.valid = true;
    key.mvp_valid = false;
    return false;
}

RenderEnvDelta check_and_update_render_env_key(RenderEnvKey& key, Matrix4& last_world, bool& last_world_valid,
                                               const Matrix4& world) {
    RenderEnvDelta out{};
    const bool proj_target_same = key.valid && key.target_w == g_target_w && key.target_h == g_target_h &&
                                  key.into_texture == g_target_is_texture && key.proj.bit_equals(g_gl.proj);
    if (proj_target_same && key.view.bit_equals(g_gl.view) && last_world_valid &&
        last_world.bit_equals(world)) {
        out.full_same = true;
        out.mvp_proj_same = true;
        return out;
    }
    const Matrix4 cur_mvp = current_cam_env().vp * world;
    if (proj_target_same && key.mvp_valid && key.mvp.bit_equals(cur_mvp)) {
        out.mvp_proj_same = true;
    }
    key.view = g_gl.view;
    key.proj = g_gl.proj;
    key.mvp = cur_mvp;
    key.target_w = g_target_w;
    key.target_h = g_target_h;
    key.into_texture = g_target_is_texture;
    key.valid = true;
    key.mvp_valid = true;
    last_world = world;
    last_world_valid = true;
    return out;
}

bool submit_draw_call_cached(CachedDrawBinding& b, Material* material, const PropertySheet* override_props,
                             const std::vector<std::string>* extra_keywords, const Matrix4& world,
                             bool camera_pass_only, const gfx::DrawCall& call, bool prevalidated,
                             bool env_unchanged) {
    sync_deferred_blit_for_draw();
    flush_legacy_prepass();
    gfx::Device* dev = device();
    if (!dev || !material || material->is_destroyed() || !material->shader || material->shader->is_destroyed() ||
        !material->shader->data || call.index_count == 0)
        return false;

    const bool ready = prevalidated ? true : cached_draw_binding_ready(b, material, extra_keywords, camera_pass_only);
    if (ready) {
        const bool world_changed_fast = !env_unchanged && !b.world.bit_equals(world);
        if (world_changed_fast) {
            b.state.front_ccw = b.into_texture ^ (matrix_det3(world) < 0.0f);
        }
        if (!b.env_params.empty() && !(env_unchanged && !b.reads_camera_params)) {
            const bool target_changed = (b.target_w != g_target_w || b.target_h != g_target_h);
            const bool proj_changed = !b.proj.bit_equals(g_gl.proj);
            const bool world_changed = !b.world.bit_equals(world);
            const bool view_changed = !b.view.bit_equals(g_gl.view);
            const Camera* cam = g_current;
            const float cn = cam ? cam->near_clip : 0.3f;
            const float cf = cam ? cam->far_clip : 1000.0f;
            const float co = cam ? cam->orthographic_size : 1.0f;
            const bool cor = cam ? cam->orthographic : false;
            bool cam_params_changed = false;
            if (b.reads_camera_params) {
                cam_params_changed = (b.camera != cam || b.cam_near != cn || b.cam_far != cf ||
                                      b.cam_ortho_size != co || b.cam_ortho != cor);
            }
            bool mvp_changed = false;
            Matrix4 cur_mvp;
            if (b.reads_mvp && (world_changed || view_changed || proj_changed)) {
                cur_mvp = current_cam_env().vp * world;
                mvp_changed = !b.mvp.bit_equals(cur_mvp);
            }
            const bool need_env_update = target_changed || proj_changed || cam_params_changed || mvp_changed ||
                                         (b.reads_world_or_view && (world_changed || view_changed));
            if (need_env_update) {
                const DrawEnv env = make_env(world);
                uint64_t dirty_cb_mask = 0;
                bool dirty_cb_overflow = false;
                for (const auto& ep : b.env_params) {
                    bool param_dirty = false;
                    switch (ep.kind) {
                        case Builtins::ObjectToWorld:
                        case Builtins::WorldToObject:
                        case Builtins::WorldTransformParams: param_dirty = world_changed; break;
                        case Builtins::MatrixV:
                        case Builtins::MatrixInvV: param_dirty = view_changed; break;
                        case Builtins::MatrixVP: param_dirty = view_changed || proj_changed; break;
                        case Builtins::MatrixMV: param_dirty = world_changed || view_changed; break;
                        case Builtins::MatrixMVP: param_dirty = mvp_changed; break;
                        case Builtins::MatrixP:
                        case Builtins::CameraProjection:
                        case Builtins::CameraInvProjection: param_dirty = proj_changed; break;
                        case Builtins::ScreenParams: param_dirty = target_changed; break;
                        case Builtins::ProjectionParams:
                        case Builtins::ZBufferParams:
                        case Builtins::OrthoParams: param_dirty = cam_params_changed || target_changed; break;
                        default: param_dirty = true; break;
                    }
                    if (!param_dirty) continue;
                    auto& cb = b.cbs[ep.cb_index];
                    const CBParam& cp = *ep.param;
                    if (cp.offset < 0 || size_t(cp.offset) >= cb.bytes.size()) continue;
                    if (ep.kind == Builtins::MatrixMVP) {
                        write_fast_mat(cp, cur_mvp.m, cb.bytes.data(), cb.bytes.size());
                    } else {
                        write_builtin_param(ep.kind, cp, world, *env.cam, cb.bytes.data(), cb.bytes.size(), false,
                                            nullptr, &env.neg_det);
                    }
                    if (ep.cb_index < 64) dirty_cb_mask |= (uint64_t(1) << ep.cb_index);
                    else dirty_cb_overflow = true;
                }
                if (dirty_cb_overflow) {
                    for (auto& cb : b.cbs) cb.version = next_cb_version();
                } else {
                    while (dirty_cb_mask != 0) {
                        const unsigned idx = unsigned(__builtin_ctzll(dirty_cb_mask));
                        b.cbs[idx].version = next_cb_version();
                        dirty_cb_mask &= dirty_cb_mask - 1;
                    }
                }
                b.world = world;
                b.view = g_gl.view;
                b.proj = g_gl.proj;
                if (b.reads_mvp && (world_changed || view_changed || proj_changed)) b.mvp = cur_mvp;
                b.target_w = g_target_w;
                b.target_h = g_target_h;
                b.camera = cam;
                b.cam_near = cn;
                b.cam_far = cf;
                b.cam_ortho_size = co;
                b.cam_ortho = cor;
            }
        }
        if (world_changed_fast) b.world = world;
        if (!b.time_params.empty()) {
            const float st = shader_time();
            const float dt = player::state.delta_time;
            if (std::memcmp(&b.last_shader_time, &st, sizeof(float)) != 0 ||
                std::memcmp(&b.last_delta_time, &dt, sizeof(float)) != 0) {
                for (const auto& ep : b.time_params) {
                    auto& cb = b.cbs[ep.cb_index];
                    const CBParam& cp = *ep.param;
                    if (cp.offset < 0 || size_t(cp.offset) >= cb.bytes.size()) continue;
                    float v[4] = {};
                    switch (ep.kind) {
                        case Builtins::Time:
                            v[0] = st / 20;
                            v[1] = st;
                            v[2] = st * 2;
                            v[3] = st * 3;
                            break;
                        case Builtins::SinTime:
                            std::memcpy(v, eval_sin_time(st), sizeof(v));
                            break;
                        case Builtins::CosTime:
                            std::memcpy(v, eval_cos_time(st), sizeof(v));
                            break;
                        case Builtins::DeltaTime:
                            v[0] = dt;
                            v[1] = dt > 0 ? 1 / dt : 0;
                            v[2] = dt;
                            v[3] = dt > 0 ? 1 / dt : 0;
                            break;
                        default: continue;
                    }
                    pack_param(cp, v, 1, cb.bytes.data() + cp.offset, cb.bytes.size() - size_t(cp.offset));
                    cb.version = next_cb_version();
                }
                b.last_shader_time = st;
                b.last_delta_time = dt;
            }
        }
        if (!b.cam_pos_params.empty()) {
            const Vector3& cp_pos = current_cam_env().camera_pos;
            if (std::memcmp(&b.cam_pos, &cp_pos, sizeof(Vector3)) != 0) {
                const float v[4] = {cp_pos.x, cp_pos.y, cp_pos.z, 1.0f};
                for (const auto& ep : b.cam_pos_params) {
                    auto& cb = b.cbs[ep.cb_index];
                    const CBParam& cp = *ep.param;
                    if (cp.offset < 0 || size_t(cp.offset) >= cb.bytes.size()) continue;
                    pack_param(cp, v, 1, cb.bytes.data() + cp.offset, cb.bytes.size() - size_t(cp.offset));
                    cb.version = next_cb_version();
                }
                b.cam_pos = cp_pos;
            }
        }
        if (!b.ambient_params.empty()) {
            const FrameAmbient& fa = frame_ambient();
            if (b.last_ambient_ver != fa.version) {
                for (const auto& ep : b.ambient_params) {
                    auto& cb = b.cbs[ep.cb_index];
                    if (write_ambient_builtin(ep.kind, *ep.param, fa, cb.bytes.data(), cb.bytes.size()))
                        cb.version = next_cb_version();
                }
                b.last_ambient_ver = fa.version;
            }
        }

        for (const auto& cb : b.cbs)
            dev->set_constants_versioned(cb.stage, cb.slot, cb.bytes.data(), cb.bytes.size(), cb.version);
        for (auto& ts : b.textures) {
            gfx::Texture* g = ts.tex ? ts.tex->gpu() : nullptr;
            if (!g) {
                if (!ts.default_gpu) ts.default_gpu = default_for(b.sd, ts.prop);
                g = ts.default_gpu;
            }
            dev->set_texture(ts.stage, ts.slot, g);
            if (ts.sampler_slot >= 0) dev->set_sampler(ts.stage, ts.sampler_slot, ts.tex ? ts.tex->sampler() : gfx::Sampler());
        }
        for (const auto& is : b.inline_samplers) dev->set_sampler(is.stage, is.slot, is.sampler);

        gfx::DrawCall geometry = call;
        geometry.vs = b.vs;
        geometry.ps = b.ps;
        geometry.state = b.state;
        return dev->draw_checked(geometry);
    }

    const ShaderData& sd = *material->shader->data;
    const SubShader* sub = sd.active();
    if (!sub) return false;
    const Material::PassCache* pc =
        resolve_material_pass_cache(material, sd, sub, extra_keywords, camera_pass_only, false);
    if (!pc || !pc->valid_single_pass || pc->grab_pass_index >= 0 || pc->lit_base) {
        b.clear();
        return submit_draw_call(material, override_props, extra_keywords, world, camera_pass_only, call);
    }
    if (!pc->programs.vs || !pc->programs.ps) {
        b.clear();
        return false;
    }

    b.clear();
    const Props props{override_props, &material->props, &sd, nullptr};
    const DrawEnv env = make_env(world);
    const Builtins& bi = builtins();

    auto build_stage = [&](gfx::Stage stage, const ProgramVariant& v) {
        ensure_param_meta(v);
        for (const CBLayout& cb : v.cbs) {
            if (cb.slot < 0 || cb.size <= 0) continue;
            const uint32_t cb_idx = uint32_t(b.cbs.size());
            CachedDrawBinding::CB out;
            out.stage = stage;
            out.slot = cb.slot;
            out.bytes.assign(size_t(cb.size), 0);
            for (const CBParam& cp : cb.params) {
                write_param(cp, env, props, out.bytes.data(), out.bytes.size());
                const uint8_t kind = bi.kind_of(cp.prop);
                if (kind != Builtins::None && kind != Builtins::ColorSpaceDouble &&
                    kind != Builtins::ProbesOcclusion) {
                    if (kind == Builtins::Time || kind == Builtins::SinTime || kind == Builtins::CosTime ||
                        kind == Builtins::DeltaTime) {
                        b.time_params.push_back({cb_idx, &cp, kind});
                    } else if (kind == Builtins::CameraPos) {
                        b.cam_pos_params.push_back({cb_idx, &cp, kind});
                    } else if (is_ambient_builtin(kind)) {
                        b.ambient_params.push_back({cb_idx, &cp, kind});
                    } else {
                        b.env_params.push_back({cb_idx, &cp, kind});
                        if (kind == Builtins::ProjectionParams || kind == Builtins::ZBufferParams ||
                            kind == Builtins::OrthoParams) {
                            b.reads_camera_params = true;
                        } else if (kind == Builtins::MatrixMVP) {
                            b.reads_mvp = true;
                        } else if (kind == Builtins::ObjectToWorld || kind == Builtins::WorldToObject ||
                                   kind == Builtins::WorldTransformParams ||
                                   kind == Builtins::MatrixVP || kind == Builtins::MatrixV ||
                                   kind == Builtins::MatrixInvV || kind == Builtins::MatrixMV) {
                            b.reads_world_or_view = true;
                        }
                    }
                } else if (kind == Builtins::None) {
                    record_global_dep(b, cp.prop, props);
                    const Derived& d = derived(cp.prop);
                    if (d.kind != Derived::None) {
                        record_global_dep(b, d.base, props);
                        if (d.kind == Derived::TexelSize) {
                            const PropValue* base = lookup(d.base, props);
                            Texture* bt = base ? base->texture() : nullptr;
                            Texture* t = (bt && !bt->is_destroyed()) ? bt : nullptr;
                            int iw = 4, ih = 4;
                            if (t) t->sampled_size(iw, ih);
                            b.texel_deps.push_back({t, iw, ih});
                        }
                    }
                }
            }
            out.version = next_cb_version();
            dev->set_constants_versioned(stage, out.slot, out.bytes.data(), out.bytes.size(), out.version);
            b.cbs.push_back(std::move(out));
        }
        const gfx::Program* stage_prog = stage == gfx::Stage::Vertex ? pc->programs.vs : pc->programs.ps;
        for (const TexBinding& tb : v.textures) {
            if (stage_prog && !stage_prog->reads_texture_slot(tb.slot)) continue;
            record_global_dep(b, tb.prop, props);
            Texture* t = texture_of(tb.prop, props);
            gfx::Texture* g = t ? t->gpu() : nullptr;
            gfx::Texture* def_gpu = nullptr;
            if (!g) {
                def_gpu = default_for(props.shader, tb.prop);
                g = def_gpu;
            }
            dev->set_texture(stage, tb.slot, g);
            if (tb.sampler_slot >= 0) dev->set_sampler(stage, tb.sampler_slot, t ? t->sampler() : gfx::Sampler());
            b.textures.push_back({stage, tb.slot, tb.sampler_slot, tb.prop, t, def_gpu});
        }
        for (const InlineSampler& is : v.samplers) {
            const gfx::Sampler s = decode_inline_sampler(is.flags);
            dev->set_sampler(stage, is.slot, s);
            b.inline_samplers.push_back({stage, is.slot, s});
        }
    };

    build_stage(gfx::Stage::Vertex, *pc->vs);
    build_stage(gfx::Stage::Fragment, *pc->ps);

    const ShaderPass& pass = sub->passes[size_t(pc->single_pass_index)];
    record_pass_state_global_deps(b, pass.state, props);
    b.vs = pc->programs.vs;
    b.ps = pc->programs.ps;
    b.state = resolve_state(pass.state, props, env.into_texture ^ env.neg_det);
    apply_engine_stencil(b.state, g_stencil_override, g_reserved_stencil_bits);

    b.dev = dev;
    b.mat = material;
    b.shader_id = material->shader->instance_id;
    b.sd = &sd;
    b.sub = sub;
    b.global_kw_gen = global_keywords_generation();
    b.mat_kw_ver = material->keywords_version;
    b.mat_kw_count = material->keywords.size();
    const size_t extra_n = extra_keywords ? extra_keywords->size() : 0;
    b.has_extra_kw = (extra_n == 1);
    b.extra_kw = (extra_n == 1) ? (*extra_keywords)[0] : std::string();
    b.camera_pass_only = camera_pass_only;
    b.mat_props_ver = material->props.version();
    b.global_props_ver = global_properties().version();
    b.tex_state_gen = texture_state_generation();
    b.into_texture = g_target_is_texture;
    b.reserved_stencil = g_reserved_stencil_bits;
    b.has_stencil_override = (g_stencil_override != nullptr);
    b.stencil_override = g_stencil_override ? *g_stencil_override : StencilOverride{};
    b.world = world;
    b.view = g_gl.view;
    b.proj = g_gl.proj;
    if (b.reads_mvp) b.mvp = env.cam->vp * world;
    b.target_w = g_target_w;
    b.target_h = g_target_h;
    b.camera = g_current;
    b.cam_near = g_current ? g_current->near_clip : 0.3f;
    b.cam_far = g_current ? g_current->far_clip : 1000.0f;
    b.cam_ortho_size = g_current ? g_current->orthographic_size : 1.0f;
    b.cam_ortho = g_current ? g_current->orthographic : false;
    b.cam_pos = env.cam->camera_pos;
    b.last_shader_time = shader_time();
    b.last_delta_time = player::state.delta_time;
    b.last_ambient_ver = b.ambient_params.empty() ? 0 : frame_ambient().version;
    b.valid = true;

    gfx::DrawCall geometry = call;
    geometry.vs = b.vs;
    geometry.ps = b.ps;
    geometry.state = b.state;
    return dev->draw_checked(geometry);
}

static void compute_lightmap_uniforms(const BakedLightmap& map, const Renderer* renderer, float out_st[4],
                                      float out_hdr[4]) {
    // Mesh channel 5 supplies TEXCOORD1. A static batch has already transformed those UVs
    // into atlas space, even though each renderer still reports its original scale/offset.
    const auto* mesh = fast_object_cast<MeshRenderer>(renderer);
    const Vector4 st = mesh && mesh->batch_count ? Vector4{1, 1, 0, 0} : map.scale_offset;
    out_st[0] = st.x;
    out_st[1] = st.y;
    out_st[2] = st.z;
    out_st[3] = st.w;
    const int format = map.color->texture_format;
    const bool hdr = format == fmt::tex::BC6H || format == fmt::tex::RGBAHalf || format == fmt::tex::RGBAFloat;
    const bool linear = assets::settings().active_color_space == 1;
    out_hdr[0] = hdr ? 1.0f : (linear ? 34.493242f : 5.0f);
    out_hdr[1] = (!hdr && linear) ? 2.2f : 1.0f;
    out_hdr[2] = 0.0f;
    out_hdr[3] = 0.0f;
}

// Unity's PC lightmap decoder takes an RGBM multiplier and exponent. Full HDR maps already
// contain radiance. The shader does the decoding, including the alpha channel on RGBM maps.
static void bind_lightmap(const BakedLightmap& map, const Renderer* renderer, PropertySheet& values,
                          std::vector<std::string>& keywords) {
    static const int32_t color = property_id("unity_Lightmap"), direction = property_id("unity_LightmapInd"),
                         mask = property_id("unity_ShadowMask"), transform = property_id("unity_LightmapST"),
                         decode = property_id("unity_Lightmap_HDR");
    keywords.emplace_back("LIGHTMAP_ON");
    values.set_texture(color, map.color);
    if (map.mode == 1 && map.direction) {
        keywords.emplace_back("DIRLIGHTMAP_COMBINED");
        values.set_texture(direction, map.direction);
    }
    if (map.shadow_mask) {
        keywords.emplace_back("SHADOWS_SHADOWMASK");
        values.set_texture(mask, map.shadow_mask);
    }
    float atlas[4], params[4];
    compute_lightmap_uniforms(map, renderer, atlas, params);
    values.set_vector(transform, atlas);
    values.set_vector(decode, params);
}

static bool legacy_passes(const SubShader& sub, const ShaderPass*& base, const ShaderPass*& final) {
    const uint32_t n = uint32_t(sub.passes.size());
    bool valid = (sub.prepass_base_idx != -2 && sub.prepass_pass_count == n);
    if (valid && sub.prepass_base_idx >= 0 && sub.prepass_final_idx >= 0) {
        const ShaderPass& bp = sub.passes[size_t(sub.prepass_base_idx)];
        const ShaderPass& fp = sub.passes[size_t(sub.prepass_final_idx)];
        if (bp.type != 0 || light_mode_of(bp) != LightMode::PrePassBase || fp.type != 0 ||
            light_mode_of(fp) != LightMode::PrePassFinal)
            valid = false;
    }
    if (!valid) {
        int16_t b = -1, f = -1;
        for (uint32_t i = 0; i < n; ++i) {
            const ShaderPass& pass = sub.passes[i];
            if (pass.type != 0) continue;
            switch (light_mode_of(pass)) {
                case LightMode::PrePassBase:
                    if (b < 0) b = int16_t(i);
                    break;
                case LightMode::PrePassFinal:
                    if (f < 0) f = int16_t(i);
                    break;
                default: break;
            }
        }
        sub.prepass_base_idx = b;
        sub.prepass_final_idx = f;
        sub.prepass_pass_count = n;
    }
    if (sub.prepass_base_idx < 0 || sub.prepass_final_idx < 0) return false;
    base = &sub.passes[size_t(sub.prepass_base_idx)];
    final = &sub.passes[size_t(sub.prepass_final_idx)];
    return true;
}

bool detail::material_uses_legacy_prepass(const Material* material) {
    if (!g_current || g_current->rendering_path != Camera::DeferredLighting || g_current->orthographic ||
        !material || material->is_destroyed() || !material->shader || material->shader->is_destroyed() ||
        !material->shader->data || material->queue() > 2500)
        return false;
    const SubShader* sub = material->shader->data->active();
    const ShaderPass *base = nullptr, *final = nullptr;
    return sub && legacy_passes(*sub, base, final);
}

bool particle_uses_legacy_prepass(Material* material) {
    return detail::material_uses_legacy_prepass(material);
}

struct Material::LegacyPrepassCache {
    enum TexOverride : uint8_t {
        TexNone = 0,
        TexLightBuffer = 1,
        TexNormals = 2,
        TexLmColor = 3,
        TexLmDir = 4,
        TexLmMask = 5,
    };
    struct PassStateSnap {
        float ztest = 0, zwrite = 0, cull = 0, col_mask = 0, offset_factor = 0, offset_units = 0;
        bool has_stencil = false;
        static PassStateSnap of(const PassState& s) {
            return {s.ztest.value, s.zwrite.value, s.cull.value, s.col_mask.value,
                    s.offset_factor.value, s.offset_units.value, s.has_stencil};
        }
        bool operator!=(const PassStateSnap& o) const {
            return ztest != o.ztest || zwrite != o.zwrite || cull != o.cull || col_mask != o.col_mask ||
                   offset_factor != o.offset_factor || offset_units != o.offset_units || has_stencil != o.has_stencil;
        }
    };
    struct BakedCBSlot {
        uint16_t cb_idx = 0;
        const CBParam* cp = nullptr;
    };
    struct FinalIndex {
        std::vector<uint8_t> tex_override_kind;
        std::vector<BakedCBSlot> lm_st_slots;
        std::vector<BakedCBSlot> lm_hdr_slots;
    };
    struct FinalSlot {
        struct LmTexCache {
            const Texture* tex = nullptr;
            gfx::Texture* gpu = nullptr;
            gfx::Sampler smp{};
            uint64_t tex_gen = 0;
            uint32_t touch_frame = 0;
        };
        bool resolved = false;
        bool valid = false;
        bool hdr = false;
        bool reads_light_buffer = false;
        bool reads_normals = false;
        bool reads_light_uniforms = false;
        bool has_any_tex_override = false;
        bool has_unsupported_override = false;
        bool has_last_lm = false;
        const gfx::Program* resolved_vs_prog = nullptr;
        const gfx::Program* resolved_ps_prog = nullptr;
        Material::PassCache pc;
        uint64_t indexed_plan_gen = 0;
        PassStateSnap state_snap{};
        std::shared_ptr<const FinalIndex> index;
        uint64_t last_lm_plan_gen = 0;
        uint64_t last_lm_mat_ver = 0;
        uint64_t last_lm_global_ver = 0;
        float last_lm_st[4]{};
        float last_lm_hdr[4]{};
        LmTexCache lm_tex_cache[3]{};  // 0: TexLmColor, 1: TexLmDir, 2: TexLmMask
    };

    const gfx::Device* dev = nullptr;
    const ShaderData* sd = nullptr;
    const SubShader* sub = nullptr;
    int32_t shader_id = 0;
    uint64_t global_kw_gen = ~uint64_t(0);
    uint64_t mat_kw_ver = 0;
    size_t mat_kw_count = 0;
    int16_t base_idx = -1;
    int16_t final_idx = -1;
    uint32_t pass_count = 0;
    const void* base_vs_cache = nullptr;
    const void* base_ps_cache = nullptr;
    const void* final_vs_cache = nullptr;
    const void* final_ps_cache = nullptr;
    size_t base_vs_n = 0;
    size_t base_ps_n = 0;
    size_t final_vs_n = 0;
    size_t final_ps_n = 0;
    const gfx::Program* base_resolved_vs_prog = nullptr;
    const gfx::Program* base_resolved_ps_prog = nullptr;

    bool base_resolved = false;
    bool base_valid = false;
    bool base_reads_lightmap = false;
    bool base_state_valid = false;
    bool base_state_reads_mat = true;
    bool base_state_reads_global = false;
    uint64_t base_indexed_gen = 0;
    uint64_t base_state_mat_ver = 0;
    uint64_t base_state_global_ver = 0;
    PassStateSnap base_state_snap{};
    PassStateSnap base_resolved_snap{};
    gfx::PipelineState base_resolved_state{};
    Material::PassCache base_pc;

    // Indexed by: bit 0 = want_hdr, bit 1 = LIGHTMAP_ON, bit 2 = DIRLIGHTMAP_COMBINED, bit 3 = SHADOWS_SHADOWMASK.
    // Lazily allocated so materials only pay for the 1-2 masks they actually draw with.
    std::unique_ptr<FinalSlot> finals[16];
};

void Material::LegacyPrepassCacheDeleter::operator()(Material::LegacyPrepassCache* p) const { delete p; }

struct Material::MultiPassCache {
    static constexpr int kMaxPasses = 4;
    const gfx::Device* dev = nullptr;
    const ShaderData* sd = nullptr;
    const SubShader* sub = nullptr;
    int32_t shader_id = 0;
    uint64_t global_kw_gen = ~uint64_t(0);
    uint64_t mat_kw_ver = 0;
    size_t mat_kw_count = 0;
    uint32_t pass_count = 0;
    bool valid = false;
    uint8_t count = 0;
    int16_t pass_idx[kMaxPasses]{-1, -1, -1, -1};
    Material::PassCache passes[kMaxPasses];
};

void Material::MultiPassCacheDeleter::operator()(Material::MultiPassCache* p) const { delete p; }

struct Material::ForwardLightmapCache {
    static constexpr int kMaxPasses = 4;
    enum LmTexKind : uint8_t { LmNone = 0, LmColor = 1, LmDir = 2, LmMask = 3 };
    struct BakedCBSlot {
        uint16_t cb_idx = 0;
        const CBParam* cp = nullptr;
    };
    struct LmIndex {
        std::vector<uint8_t> tex_override_kind;
        std::vector<BakedCBSlot> lm_st_slots;
        std::vector<BakedCBSlot> lm_hdr_slots;
    };
    struct PassSlot {
        struct LmTexCache {
            const Texture* tex = nullptr;
            gfx::Texture* gpu = nullptr;
            gfx::Sampler smp{};
            uint64_t tex_gen = 0;
            uint32_t touch_frame = 0;
        };
        bool resolved = false;
        bool valid = false;
        bool has_any_lm_tex = false;
        bool has_unsupported_override = false;
        bool has_last_lm = false;
        const gfx::Program* resolved_vs_prog = nullptr;
        const gfx::Program* resolved_ps_prog = nullptr;
        Material::PassCache pc;
        uint64_t indexed_plan_gen = 0;
        std::shared_ptr<const LmIndex> index;
        uint64_t last_lm_plan_gen = 0;
        uint64_t last_lm_mat_ver = 0;
        uint64_t last_lm_global_ver = 0;
        float last_lm_st[4]{};
        float last_lm_hdr[4]{};
        LmTexCache lm_tex_cache[3]{};  // 0: LmColor, 1: LmDir, 2: LmMask
    };
    struct MaskSlot {
        PassSlot passes[kMaxPasses];
    };

    const gfx::Device* dev = nullptr;
    const ShaderData* sd = nullptr;
    const SubShader* sub = nullptr;
    int32_t shader_id = 0;
    uint64_t global_kw_gen = ~uint64_t(0);
    uint64_t mat_kw_ver = 0;
    size_t mat_kw_count = 0;
    uint32_t pass_count = 0;
    bool valid = false;
    uint8_t count = 0;
    int16_t grab_pass_index = -1;
    int16_t add_pass_index = -1;
    int16_t pass_idx[kMaxPasses]{-1, -1, -1, -1};
    bool is_forward_base[kMaxPasses]{};
    const void* pass_vs_cache[kMaxPasses]{};
    const void* pass_ps_cache[kMaxPasses]{};
    size_t pass_vs_n[kMaxPasses]{};
    size_t pass_ps_n[kMaxPasses]{};
    // Indexed by: bit 0 = DIRLIGHTMAP_COMBINED, bit 1 = SHADOWS_SHADOWMASK (LIGHTMAP_ON always set).
    std::unique_ptr<MaskSlot> masks[4];
};

void Material::ForwardLightmapCacheDeleter::operator()(Material::ForwardLightmapCache* p) const { delete p; }

struct Material::BlitPassCache {
    static constexpr int kMaxPasses = 12;
    struct PassSlot {
        bool resolved = false;
        bool valid = false;
        const gfx::Program* resolved_vs_prog = nullptr;
        const gfx::Program* resolved_ps_prog = nullptr;
        const void* pass_vs_cache = nullptr;
        const void* pass_ps_cache = nullptr;
        size_t pass_vs_n = 0;
        size_t pass_ps_n = 0;
        Material::PassCache pc;
    };

    const gfx::Device* dev = nullptr;
    const ShaderData* sd = nullptr;
    const SubShader* sub = nullptr;
    int32_t shader_id = 0;
    uint64_t global_kw_gen = ~uint64_t(0);
    uint64_t mat_kw_ver = 0;
    size_t mat_kw_count = 0;
    uint32_t pass_count = 0;
    PassSlot passes[kMaxPasses];
};

void Material::BlitPassCacheDeleter::operator()(Material::BlitPassCache* p) const { delete p; }

namespace {

struct LegacyPrepassIds {
    int32_t light_buffer;
    int32_t camera_normals;
    int32_t lm_color;
    int32_t lm_dir;
    int32_t lm_mask;
    int32_t lm_st;
    int32_t lm_hdr;
    LegacyPrepassIds()
        : light_buffer(property_id("_LightBuffer")),
          camera_normals(property_id("_CameraNormalsTexture")),
          lm_color(property_id("unity_Lightmap")),
          lm_dir(property_id("unity_LightmapInd")),
          lm_mask(property_id("unity_ShadowMask")),
          lm_st(property_id("unity_LightmapST")),
          lm_hdr(property_id("unity_Lightmap_HDR")) {}
    bool is_lm_prop(int32_t id) const {
        return id == lm_color || id == lm_dir || id == lm_mask || id == lm_st || id == lm_hdr;
    }
    bool is_overridden_tex(int32_t id, bool has_lm) const {
        if (id == light_buffer || id == camera_normals) return true;
        return has_lm && (id == lm_color || id == lm_dir || id == lm_mask);
    }
};

const LegacyPrepassIds& legacy_prepass_ids() {
    static const LegacyPrepassIds ids;
    return ids;
}

enum class LegacyCachedResult : uint8_t { Handled, NotLegacy, FallbackSlow };

Material::LegacyPrepassCache& ensure_legacy_prepass_cache(const Material* material, const ShaderData& sd,
                                                          const SubShader& sub) {
    gfx::Device* dev = device();
    if (!material->pass_cache_) material->pass_cache_ = std::make_unique<Material::PassCaches>();
    auto& lpc_ptr = material->pass_cache_->legacy_prepass;
    if (!lpc_ptr) lpc_ptr.reset(new Material::LegacyPrepassCache());
    Material::LegacyPrepassCache& cache = *lpc_ptr;

    const uint64_t ggen = global_keywords_generation();
    const uint32_t pcount = uint32_t(sub.passes.size());
    const ShaderPass* bp =
        (sub.prepass_base_idx >= 0 && uint32_t(sub.prepass_base_idx) < pcount) ? &sub.passes[size_t(sub.prepass_base_idx)] : nullptr;
    const ShaderPass* fp = (sub.prepass_final_idx >= 0 && uint32_t(sub.prepass_final_idx) < pcount)
                               ? &sub.passes[size_t(sub.prepass_final_idx)]
                               : nullptr;
    const void* bvc = bp ? bp->vs.cache.get() : nullptr;
    const void* bpc = bp ? bp->ps.cache.get() : nullptr;
    const void* fvc = fp ? fp->vs.cache.get() : nullptr;
    const void* fpc = fp ? fp->ps.cache.get() : nullptr;
    const size_t bvn = bp ? bp->vs.variants.size() : 0;
    const size_t bpn = bp ? bp->ps.variants.size() : 0;
    const size_t fvn = fp ? fp->vs.variants.size() : 0;
    const size_t fpn = fp ? fp->ps.variants.size() : 0;
    if (cache.dev != dev || cache.shader_id != material->shader->instance_id || cache.sd != &sd || cache.sub != &sub ||
        cache.global_kw_gen != ggen || cache.mat_kw_ver != material->keywords_version ||
        cache.mat_kw_count != material->keywords.size() || cache.base_idx != sub.prepass_base_idx ||
        cache.final_idx != sub.prepass_final_idx || cache.pass_count != pcount || cache.base_vs_cache != bvc ||
        cache.base_ps_cache != bpc || cache.final_vs_cache != fvc || cache.final_ps_cache != fpc ||
        cache.base_vs_n != bvn || cache.base_ps_n != bpn || cache.final_vs_n != fvn || cache.final_ps_n != fpn) {
        cache = Material::LegacyPrepassCache{};
        cache.dev = dev;
        cache.shader_id = material->shader->instance_id;
        cache.sd = &sd;
        cache.sub = &sub;
        cache.global_kw_gen = ggen;
        cache.mat_kw_ver = material->keywords_version;
        cache.mat_kw_count = material->keywords.size();
        cache.base_idx = sub.prepass_base_idx;
        cache.final_idx = sub.prepass_final_idx;
        cache.pass_count = pcount;
        cache.base_vs_cache = bvc;
        cache.base_ps_cache = bpc;
        cache.final_vs_cache = fvc;
        cache.final_ps_cache = fpc;
        cache.base_vs_n = bvn;
        cache.base_ps_n = bpn;
        cache.final_vs_n = fvn;
        cache.final_ps_n = fpn;
    }
    return cache;
}

Material::LegacyPrepassCache::FinalSlot& resolve_legacy_final_slot(Material::LegacyPrepassCache& cache,
                                                                   const Material* material, const ShaderData& sd,
                                                                   const ShaderPass& final_pass, uint8_t mask) {
    if (!cache.finals[mask]) cache.finals[mask] = std::make_unique<Material::LegacyPrepassCache::FinalSlot>();
    Material::LegacyPrepassCache::FinalSlot& fe = *cache.finals[mask];
    if (fe.resolved && fe.valid &&
        (fe.pc.vs->program.get() != fe.resolved_vs_prog || fe.pc.ps->program.get() != fe.resolved_ps_prog)) {
        fe = Material::LegacyPrepassCache::FinalSlot{};
    }
    if (!fe.resolved) {
        fe.resolved = true;
        const bool want_hdr = (mask & 1u) != 0;
        const bool has_lm = (mask & 2u) != 0;
        const bool dir_lm = (mask & 4u) != 0;
        const bool shadow_mask = (mask & 8u) != 0;
        static std::vector<std::string> kw;
        kw.assign(material->keywords.begin(), material->keywords.end());
        if (has_lm) {
            kw.emplace_back("LIGHTMAP_ON");
            if (dir_lm) kw.emplace_back("DIRLIGHTMAP_COMBINED");
            if (shadow_mask) kw.emplace_back("SHADOWS_SHADOWMASK");
        } else {
            kw.emplace_back("LIGHTPROBE_SH");
        }
        if (want_hdr) kw.emplace_back("UNITY_HDR_ON");
        const ProgramVariant* vs = select_variant(sd, final_pass.vs, kw);
        const ProgramVariant* ps = select_variant(sd, final_pass.ps, kw);
        if (vs && ps) {
            PairPrograms pp = pair_programs(*vs, *ps);
            if (pp.vs && pp.ps) {
                const LegacyPrepassIds& ids = legacy_prepass_ids();
                fe.pc.vs = vs;
                fe.pc.ps = ps;
                fe.pc.programs = pp;
                fe.pc.lit = true;
                fe.resolved_vs_prog = vs->program.get();
                fe.resolved_ps_prog = ps->program.get();
                fe.hdr = std::any_of(ps->keywords.begin(), ps->keywords.end(), [&](uint16_t k) {
                    return k < sd.keyword_names.size() && sd.keyword_names[k] == "UNITY_HDR_ON";
                });
                fe.reads_light_buffer = std::any_of(ps->textures.begin(), ps->textures.end(), [&](const TexBinding& t) {
                    return t.prop == ids.light_buffer && pp.ps->reads_texture_slot(t.slot);
                });
                fe.reads_normals = std::any_of(ps->textures.begin(), ps->textures.end(), [&](const TexBinding& t) {
                    return t.prop == ids.camera_normals && pp.ps->reads_texture_slot(t.slot);
                });
                fe.reads_light_uniforms = (light_reads_of(vs, ps) != 0);
                fe.valid = true;
            }
        }
    }
    return fe;
}

bool pass_state_reads_any_shader_prop(const PassState& s) {
    return pass_state_any_value(s, [](const StateValue& sv) { return sv.prop >= 0; });
}

bool pass_state_reads_any_prop(const PassState& s, const PropertySheet& ovr) {
    return pass_state_any_value(s, [&](const StateValue& sv) { return sv.prop >= 0 && ovr.find(sv.prop) != nullptr; });
}

bool pass_state_reads_global_prop(const PassState& s, const PropertySheet& mat_props) {
    return pass_state_any_value(
        s, [&](const StateValue& sv) { return sv.prop >= 0 && mat_props.find(sv.prop) == nullptr; });
}

LegacyCachedResult draw_legacy_prepass_cached(Material* material, const ShaderData& sd, const SubShader& sub,
                                              const Matrix4& world, const gfx::DrawCall& geometry,
                                              const Renderer* renderer, const gfx::DrawIndexRange* ranges = nullptr,
                                              size_t range_count = 0, const PropertySheet* override_props = nullptr,
                                              detail::TransformWorldCache* tcache = nullptr,
                                              uint32_t world_idx = detail::TransformWorldCache::kInvalid) {
    const ShaderPass *base = nullptr, *final = nullptr;
    if (!legacy_passes(sub, base, final)) return LegacyCachedResult::NotLegacy;
    if (base->state.zwrite.prop < 0 && base->state.zwrite.value == 0.0f) return LegacyCachedResult::NotLegacy;

    const bool has_overrides = override_props && !override_props->all().empty();
    const bool base_state_has_ovr = has_overrides && pass_state_reads_any_prop(base->state, *override_props);

    gfx::Device* dev = device();
    Material::LegacyPrepassCache& cache = ensure_legacy_prepass_cache(material, sd, sub);

    if (cache.base_resolved && cache.base_valid &&
        (cache.base_pc.vs->program.get() != cache.base_resolved_vs_prog ||
         cache.base_pc.ps->program.get() != cache.base_resolved_ps_prog)) {
        cache.base_resolved = false;
        cache.base_valid = false;
        cache.base_pc = Material::PassCache{};
    }
    if (!cache.base_resolved) {
        cache.base_resolved = true;
        const ProgramVariant* vs = select_variant(sd, base->vs, material->keywords);
        const ProgramVariant* ps = select_variant(sd, base->ps, material->keywords);
        if (vs && ps) {
            PairPrograms pp = pair_programs(*vs, *ps);
            if (pp.vs && pp.ps) {
                cache.base_pc.vs = vs;
                cache.base_pc.ps = ps;
                cache.base_pc.programs = pp;
                cache.base_pc.lit = false;
                cache.base_resolved_vs_prog = vs->program.get();
                cache.base_resolved_ps_prog = ps->program.get();
                cache.base_valid = true;
            }
        }
    }
    if (!cache.base_valid) return LegacyCachedResult::NotLegacy;

    const CamEnv& cur_cam = current_cam_env();
    const BakedLightmap map = lightmaps().empty() ? BakedLightmap{} : baked_lightmap(renderer);
    const bool has_lm = (map.color != nullptr);
    const bool dir_lm = has_lm && map.mode == 1 && map.direction != nullptr;
    const bool shadow_mask = has_lm && map.shadow_mask != nullptr;
    const bool want_hdr = cur_cam.want_hdr;
    const uint8_t mask = (want_hdr ? 1u : 0u) | (has_lm ? 2u : 0u) | (dir_lm ? 4u : 0u) | (shadow_mask ? 8u : 0u);

    const LegacyPrepassIds& ids = legacy_prepass_ids();
    Material::LegacyPrepassCache::FinalSlot& fe = resolve_legacy_final_slot(cache, material, sd, *final, mask);
    if (!fe.valid) return LegacyCachedResult::NotLegacy;

    const bool world_is_identity = (tcache != nullptr && world_idx != detail::TransformWorldCache::kInvalid)
                                       ? tcache->is_identity_at(world_idx)
                                       : world.is_identity();
    DrawMatrixScratch mat_scratch;
    mat_scratch.tcache = tcache;
    mat_scratch.world_idx = world_idx;
    const CamEnv* cam_ptr = &cur_cam;
    Material::PassDrawPlan* base_plan_ptr = nullptr;
    const auto cur_base_snap = Material::LegacyPrepassCache::PassStateSnap::of(base->state);
    auto ensure_base_plan = [&]() -> bool {
        if (base_plan_ptr) return true;
        Material::PassDrawPlan& bp = ensure_and_update_pass_draw_plan(
            material, sd, *base, cache.base_pc, DrawPlanKind::Direct, world, world_is_identity, cam_ptr, &mat_scratch,
            &cur_cam);
        if (cache.base_indexed_gen != bp.build_gen) {
            cache.base_indexed_gen = bp.build_gen;
            cache.base_state_snap = cur_base_snap;
            cache.base_reads_lightmap =
                bp.reads_prop(ids.lm_color) || bp.reads_prop(ids.lm_dir) ||
                bp.reads_prop(ids.lm_mask) || bp.reads_prop(ids.lm_st) || bp.reads_prop(ids.lm_hdr);
        } else if (cache.base_state_snap != cur_base_snap) {
            cache.base_state_snap = cur_base_snap;
            const Props state_props{nullptr, &material->props, &sd, nullptr};
            bp.base_state = resolve_state(base->state, state_props, false);
        }
        if (has_lm && cache.base_reads_lightmap) return false;
        base_plan_ptr = &bp;
        return true;
    };

    gfx::PipelineState base_state{};
    if (base_state_has_ovr) {
        const Props state_props{override_props, &material->props, &sd, nullptr};
        base_state = resolve_state(base->state, state_props, false);
        if (fe.reads_light_buffer || fe.reads_normals) {
            if (!ensure_base_plan()) return LegacyCachedResult::FallbackSlow;
        }
    } else if (fe.reads_light_buffer || fe.reads_normals) {
        if (!ensure_base_plan()) return LegacyCachedResult::FallbackSlow;
        base_state = base_plan_ptr->base_state;
    } else {
        const uint64_t mat_pver = material->props.value_version();
        const uint64_t global_pver = global_properties().value_version();
        if (!cache.base_state_valid || (cache.base_state_reads_mat && cache.base_state_mat_ver != mat_pver) ||
            (cache.base_state_reads_global && cache.base_state_global_ver != global_pver) ||
            cache.base_resolved_snap != cur_base_snap) {
            const Props state_props{nullptr, &material->props, &sd, nullptr};
            cache.base_resolved_state = resolve_state(base->state, state_props, false);
            const bool any_prop = pass_state_reads_any_shader_prop(base->state);
            cache.base_state_reads_mat = any_prop;
            cache.base_state_reads_global = any_prop && pass_state_reads_global_prop(base->state, material->props);
            cache.base_state_mat_ver = mat_pver;
            cache.base_state_global_ver = global_pver;
            cache.base_resolved_snap = cur_base_snap;
            cache.base_state_valid = true;
        }
        base_state = cache.base_resolved_state;
    }
    if (g_light_scissor_active) base_state.scissor = true;
    if (g_stencil_override || g_reserved_stencil_bits) {
        apply_engine_stencil(base_state, g_stencil_override, g_reserved_stencil_bits);
    }
    if (!base_state.zwrite) return LegacyCachedResult::NotLegacy;
    flush_opaque_forward_add_fast();

    const std::vector<PrepassLight>* lights_ptr = nullptr;
    uint64_t lights_ver = 0;
    const LightBlock* ambient = nullptr;
    if (fe.reads_light_buffer || fe.reads_normals || fe.reads_light_uniforms) {
        ambient = prepass_lights_view(
            lights_ptr, fe.reads_light_buffer, g_legacy_shadow.light, g_legacy_spot_shadow.light,
            g_legacy_point_shadows.lights, g_legacy_point_shadows.count, !fe.reads_light_buffer, &lights_ver);
    }
    const bool sample_normals = fe.reads_normals;
    const bool has_prepass_lights = fe.reads_light_buffer && lights_ptr && !lights_ptr->empty();
    const bool needs_targets = (sample_normals || has_prepass_lights) && (base_state.blend.write_mask & 14) == 14;
    gfx::Texture* buffer_gpu = nullptr;
    gfx::Texture* normals_gpu = nullptr;
    if (needs_targets) {
        static const std::vector<PrepassLight> kEmptyPrepassLights;
        const CamEnv& pre_cam = *cam_ptr;
        const LegacyTargets targets =
            legacy_targets(pre_cam, lights_ptr ? *lights_ptr : kEmptyPrepassLights, fe.hdr, sample_normals, lights_ver);
        buffer_gpu = targets.buffer;
        normals_gpu = targets.normals;
    }
    if (needs_targets && !normals_gpu) flush_legacy_prepass_fast();
    if (!buffer_gpu && fe.reads_light_buffer) {
        buffer_gpu = default_texture(fe.hdr ? "black" : "white");
        if (!buffer_gpu) return LegacyCachedResult::NotLegacy;
    }

    g_lit_block = ambient;
    const CamEnv* final_cam_ptr = nullptr;
    Material::PassDrawPlan& final_plan = ensure_and_update_pass_draw_plan(
        material, sd, *final, fe.pc, DrawPlanKind::Direct, world, world_is_identity, final_cam_ptr, &mat_scratch,
        cam_ptr);
    g_lit_block = nullptr;
    const CamEnv& cam = cam_ptr ? *cam_ptr : *final_cam_ptr;
    const bool neg_det = world_has_neg_det(world, world_is_identity, &mat_scratch);
    base_state.front_ccw = cam.into_texture ^ neg_det;

    const auto cur_final_snap = Material::LegacyPrepassCache::PassStateSnap::of(final->state);
    const auto& final_lay = *final_plan.layout;
    if (fe.indexed_plan_gen != final_plan.build_gen || !fe.index) {
        fe.indexed_plan_gen = final_plan.build_gen;
        fe.state_snap = cur_final_snap;
        fe.has_unsupported_override = false;
        fe.has_last_lm = false;
        fe.last_lm_plan_gen = 0;
        auto idx_ptr = std::make_shared<Material::LegacyPrepassCache::FinalIndex>();
        idx_ptr->tex_override_kind.assign(final_plan.textures.size(), Material::LegacyPrepassCache::TexNone);

        for (const auto& tp : final_plan.texel_patches) {
            if (ids.is_overridden_tex(tp.base_prop, has_lm)) {
                fe.has_unsupported_override = true;
                break;
            }
        }
        if (!fe.has_unsupported_override && has_lm) {
            for (int32_t sp : final_lay.state_props) {
                if (ids.is_lm_prop(sp)) {
                    fe.has_unsupported_override = true;
                    break;
                }
            }
        }
        if (!fe.has_unsupported_override) {
            for (const auto& pe : final_lay.param_index) {
                if (has_lm && pe.prop == ids.lm_st && pe.derived_kind == 0) {
                    idx_ptr->lm_st_slots.push_back({pe.cb_idx, pe.cp});
                } else if (has_lm && pe.prop == ids.lm_hdr && pe.derived_kind == 0) {
                    idx_ptr->lm_hdr_slots.push_back({pe.cb_idx, pe.cp});
                } else if (has_lm && pe.prop == ids.lm_color && pe.derived_kind == Derived::HDR) {
                    // Handled directly via ids.lm_hdr (derived_kind == 0) above.
                } else if (pe.derived_kind != 0 && ids.is_overridden_tex(pe.prop, has_lm)) {
                    fe.has_unsupported_override = true;
                    break;
                } else if (has_lm && pe.derived_kind == 0 &&
                           (pe.prop == ids.lm_color || (dir_lm && pe.prop == ids.lm_dir) ||
                            (shadow_mask && pe.prop == ids.lm_mask))) {
                    fe.has_unsupported_override = true;
                    break;
                }
            }
        }
        fe.has_any_tex_override = false;
        if (!fe.has_unsupported_override) {
            for (size_t i = 0; i < final_plan.textures.size(); ++i) {
                const int32_t prop = final_plan.textures[i].prop;
                uint8_t ovr = Material::LegacyPrepassCache::TexNone;
                if (prop == ids.light_buffer) {
                    ovr = Material::LegacyPrepassCache::TexLightBuffer;
                } else if (prop == ids.camera_normals) {
                    ovr = Material::LegacyPrepassCache::TexNormals;
                } else if (has_lm && prop == ids.lm_color) {
                    ovr = Material::LegacyPrepassCache::TexLmColor;
                } else if (dir_lm && prop == ids.lm_dir) {
                    ovr = Material::LegacyPrepassCache::TexLmDir;
                } else if (shadow_mask && prop == ids.lm_mask) {
                    ovr = Material::LegacyPrepassCache::TexLmMask;
                }
                idx_ptr->tex_override_kind[i] = ovr;
                if (ovr != Material::LegacyPrepassCache::TexNone) fe.has_any_tex_override = true;
            }
        }
        fe.index = std::move(idx_ptr);
    } else if (fe.state_snap != cur_final_snap) {
        fe.state_snap = cur_final_snap;
        const Props state_props{nullptr, &material->props, &sd, nullptr};
        final_plan.base_state = resolve_state(final->state, state_props, false);
    }
    if (fe.has_unsupported_override) return LegacyCachedResult::FallbackSlow;
    const auto& fe_idx = *fe.index;

    // Patch unity_LightmapST / unity_Lightmap_HDR into final_plan CBs only when values change or
    // when a plan rebuild / material-value / global-value update could have overwritten them.
    // Splitting ST (typically VS CB) from HDR (typically PS CB) avoids bumping PS CB versions when
    // only unity_LightmapST varies across static meshes, keeping GXM's fragment UB skip cache hot.
    if (has_lm && (!fe_idx.lm_st_slots.empty() || !fe_idx.lm_hdr_slots.empty())) {
        float atlas[4], hdr_params[4];
        compute_lightmap_uniforms(map, renderer, atlas, hdr_params);

        const bool plan_overwrote = fe.last_lm_plan_gen != final_plan.build_gen ||
                                    fe.last_lm_mat_ver != final_plan.mat_props_ver ||
                                    fe.last_lm_global_ver != final_plan.global_write_gen;
        const bool need_st = !fe_idx.lm_st_slots.empty() &&
                             (plan_overwrote || !fe.has_last_lm ||
                              std::memcmp(fe.last_lm_st, atlas, sizeof atlas) != 0);
        const bool need_hdr = !fe_idx.lm_hdr_slots.empty() &&
                              (plan_overwrote || !fe.has_last_lm ||
                               std::memcmp(fe.last_lm_hdr, hdr_params, sizeof hdr_params) != 0);
        if (need_st || need_hdr) {
            uint32_t touched_mask = 0;
            if (need_st) {
                for (const auto& s : fe_idx.lm_st_slots) {
                    auto& cb = final_plan.cbs[s.cb_idx];
                    write_fast_vec(*s.cp, atlas, cb.bytes.data(), cb.bytes.size());
                    if (s.cb_idx < 32) touched_mask |= (1u << s.cb_idx);
                    else final_plan.bump_cb(s.cb_idx, next_cb_version());
                }
                std::memcpy(fe.last_lm_st, atlas, sizeof atlas);
            }
            if (need_hdr) {
                for (const auto& s : fe_idx.lm_hdr_slots) {
                    auto& cb = final_plan.cbs[s.cb_idx];
                    write_fast_vec(*s.cp, hdr_params, cb.bytes.data(), cb.bytes.size());
                    if (s.cb_idx < 32) touched_mask |= (1u << s.cb_idx);
                    else final_plan.bump_cb(s.cb_idx, next_cb_version());
                }
                std::memcpy(fe.last_lm_hdr, hdr_params, sizeof hdr_params);
            }
            while (touched_mask) {
                const uint32_t bit = uint32_t(__builtin_ctz(touched_mask));
                touched_mask &= touched_mask - 1u;
                final_plan.bump_cb(bit, next_cb_version());
            }
            fe.last_lm_plan_gen = final_plan.build_gen;
            fe.last_lm_mat_ver = final_plan.mat_props_ver;
            fe.last_lm_global_ver = final_plan.global_write_gen;
            fe.has_last_lm = true;
        }
    }

    // Collect active MaterialPropertyBlock overrides for final_plan (skipping properties shadowed by bind_lightmap).
    struct FinalActiveOvr {
        int32_t prop = -1;
        const PropValue* pv = nullptr;
    };
    constexpr size_t kStackFinalOvr = 16;
    FinalActiveOvr stack_final_ovrs[kStackFinalOvr];
    static std::vector<FinalActiveOvr> heap_final_ovrs;
    FinalActiveOvr* final_ovrs = stack_final_ovrs;
    size_t final_ovr_count = 0;
    bool final_ovrs_heap = false;
    bool any_final_state_ovr = false;
    if (has_overrides) {
        for (const auto& kv : override_props->all()) {
            const int32_t pid = kv.first;
            if (has_lm && (pid == ids.lm_color || pid == ids.lm_st || pid == ids.lm_hdr ||
                           (dir_lm && pid == ids.lm_dir) || (shadow_mask && pid == ids.lm_mask))) {
                continue;
            }
            if (!final_plan.reads_prop(pid)) continue;
            const FinalActiveOvr o{pid, &kv.second};
            if (!final_ovrs_heap) {
                if (final_ovr_count < kStackFinalOvr) {
                    stack_final_ovrs[final_ovr_count++] = o;
                } else {
                    heap_final_ovrs.assign(stack_final_ovrs, stack_final_ovrs + final_ovr_count);
                    heap_final_ovrs.push_back(o);
                    final_ovrs = heap_final_ovrs.data();
                    final_ovr_count = heap_final_ovrs.size();
                    final_ovrs_heap = true;
                }
            } else {
                heap_final_ovrs.push_back(o);
                final_ovrs = heap_final_ovrs.data();
                final_ovr_count = heap_final_ovrs.size();
            }
            if (final_plan.reads_state_prop(pid)) any_final_state_ovr = true;
        }
    }
    auto find_final_ovr = [&](int32_t pid) -> const FinalActiveOvr* {
        for (size_t i = 0; i < final_ovr_count; ++i)
            if (final_ovrs[i].prop == pid) return &final_ovrs[i];
        return nullptr;
    };

    struct FinalPatchOp {
        uint16_t cb_idx;
        uint8_t derived_kind;
        const CBParam* cp;
        const FinalActiveOvr* ovr;
    };
    constexpr size_t kStackFinalPatches = 32;
    FinalPatchOp stack_final_patches[kStackFinalPatches];
    static std::vector<FinalPatchOp> heap_final_patches;
    FinalPatchOp* final_patches = stack_final_patches;
    size_t final_patch_count = 0;
    bool final_patches_heap = false;
    uint64_t final_dirty_cb_mask = 0;
    const size_t n_cb = final_plan.cbs.size();
    static std::vector<uint8_t> final_dirty_cb_big;
    if (final_ovr_count > 0) {
        if (n_cb > 64) final_dirty_cb_big.assign(n_cb, 0);
        const auto& pidx = final_lay.param_index;
        for (size_t oi = 0; oi < final_ovr_count; ++oi) {
            const FinalActiveOvr& o = final_ovrs[oi];
            auto it = std::lower_bound(pidx.begin(), pidx.end(), o.prop,
                                       [](const Material::PassDrawPlan::ParamEntry& e, int32_t p) { return e.prop < p; });
            for (; it != pidx.end() && it->prop == o.prop; ++it) {
                if (it->derived_kind != Derived::None &&
                    (find_final_ovr(it->cp->prop) != nullptr || global_properties().find(it->cp->prop) != nullptr))
                    continue;
                if (it->cb_idx < 64) final_dirty_cb_mask |= (uint64_t(1) << it->cb_idx);
                else final_dirty_cb_big[it->cb_idx] = 1;
                const FinalPatchOp op{it->cb_idx, it->derived_kind, it->cp, &o};
                if (!final_patches_heap) {
                    if (final_patch_count < kStackFinalPatches) {
                        stack_final_patches[final_patch_count++] = op;
                        continue;
                    }
                    heap_final_patches.assign(stack_final_patches, stack_final_patches + final_patch_count);
                    final_patches_heap = true;
                }
                heap_final_patches.push_back(op);
                final_patches = heap_final_patches.data();
                final_patch_count = heap_final_patches.size();
            }
        }
    }
    auto is_final_cb_dirty = [&](size_t ci) -> bool {
        if (final_patch_count == 0) return false;
        return ci < 64 ? ((final_dirty_cb_mask >> ci) & 1ull) != 0 : final_dirty_cb_big[ci] != 0;
    };
    auto apply_final_cb_patches = [&](size_t ci, uint8_t* dst, size_t sz) {
        for (size_t pi = 0; pi < final_patch_count; ++pi) {
            const FinalPatchOp& op = final_patches[pi];
            if (op.cb_idx != ci) continue;
            apply_param_override_patch(op.derived_kind, *op.cp, *op.ovr->pv, dst, sz);
        }
    };

    // Refresh any _TexelSize patches on final_plan before snapshotting its CBs.
    const auto& mall = material->props.all();
    if (!final_plan.texel_patches.empty()) {
        for (auto& tp : final_plan.texel_patches) {
            if (final_ovr_count > 0 && (find_final_ovr(tp.base_prop) != nullptr || find_final_ovr(tp.cp->prop) != nullptr))
                continue;
            Texture* t = nullptr;
            if (tp.mat_idx >= 0) {
                Texture* bt = mall[size_t(tp.mat_idx)].second.texture();
                t = (bt && !bt->is_destroyed()) ? bt : nullptr;
            } else if (const PropValue* gv = global_properties().find(tp.base_prop)) {
                Texture* bt = gv->texture();
                t = (bt && !bt->is_destroyed()) ? bt : nullptr;
            }
            int iw = 4, ih = 4;
            if (t) t->sampled_size(iw, ih);
            if (tp.last_w != iw || tp.last_h != ih) {
                const float w = float(iw), h = float(ih);
                const float v[4] = {1.0f / w, 1.0f / h, w, h};
                auto& cb = final_plan.cbs[tp.cb_idx];
                write_fast_vec(*tp.cp, v, cb.bytes.data(), cb.bytes.size());
                final_plan.bump_cb(tp.cb_idx, next_cb_version());
                tp.last_w = iw;
                tp.last_h = ih;
            }
        }
    }

    gfx::PipelineState final_state;
    if (any_final_state_ovr) {
        const Props state_props{override_props, &material->props, &sd, nullptr};
        final_state = resolve_state(final->state, state_props, cam.into_texture ^ neg_det);
    } else {
        final_state = final_plan.base_state;
        final_state.front_ccw = cam.into_texture ^ neg_det;
    }
    if (g_light_scissor_active) final_state.scissor = true;
    if (g_stencil_override || g_reserved_stencil_bits) {
        apply_engine_stencil(final_state, g_stencil_override, g_reserved_stencil_bits);
    }

    const bool offset_diff = (final_state.offset_factor != base_state.offset_factor ||
                              final_state.offset_units != base_state.offset_units);
    const bool separate = base_state.stencil.enabled || final_state.stencil.enabled ||
                          (base_state.ztest != 3 && base_state.ztest != 5 && base_state.ztest != 7) ||
                          (final_state.ztest != 3 && final_state.ztest != 7) ||
                          (final_state.zwrite && offset_diff);

    const size_t n_tex = final_plan.textures.size();
    const size_t n_inline_smp = final_lay.inline_samplers.size();
    const uint64_t final_mat_tex_ver = material->props.texture_version();
    const uint64_t final_tex_gen = n_tex ? texture_asset_state_generation() : 0ull;
    const uint64_t final_global_tex_ver = n_tex ? global_properties().texture_version() : 0ull;
    const uint64_t final_gy_epoch = n_tex ? texture_asset_retire_epoch() : 0ull;
    const uint32_t final_touch_stamp = n_tex ? (uint32_t(frame_number()) + 1u) : 0u;
    const gfx::Sampler point_clamp{gfx::Filter::Point, gfx::Wrap::Clamp, gfx::Wrap::Clamp};

    auto resolve_one_tex = [&](size_t i, gfx::Texture*& out_g, gfx::Sampler& out_smp) {
        auto& tp = final_plan.textures[i];
        gfx::Texture* g = nullptr;
        gfx::Sampler smp{};
        bool resolved = false;
        if (fe.has_any_tex_override) {
            switch (fe_idx.tex_override_kind[i]) {
                case Material::LegacyPrepassCache::TexLightBuffer:
                    g = buffer_gpu;
                    smp = point_clamp;
                    resolved = true;
                    break;
                case Material::LegacyPrepassCache::TexNormals:
                    if (normals_gpu) {
                        g = normals_gpu;
                        smp = point_clamp;
                        resolved = true;
                    }
                    break;
                case Material::LegacyPrepassCache::TexLmColor:
                case Material::LegacyPrepassCache::TexLmDir:
                case Material::LegacyPrepassCache::TexLmMask: {
                    const uint8_t kind = fe_idx.tex_override_kind[i];
                    Texture* lmt = kind == Material::LegacyPrepassCache::TexLmColor ? map.color
                                 : kind == Material::LegacyPrepassCache::TexLmDir   ? map.direction
                                                                                    : map.shadow_mask;
                    const int lm_slot_idx = int(kind - Material::LegacyPrepassCache::TexLmColor);
                    auto& lc = fe.lm_tex_cache[lm_slot_idx];
                    bool hit = false;
                    if (lmt && !lmt->is_destroyed() && lc.tex == lmt && lc.tex_gen == final_tex_gen && lc.gpu) {
                        if (lmt->class_id == ClassID::Texture2D) {
                            auto* t2d = static_cast<Texture2D*>(lmt);
                            if (!t2d->dirty && !t2d->cold_evicted && t2d->pack_source < 0 &&
                                t2d->tex.get() == lc.gpu) {
                                if (lc.touch_frame != final_touch_stamp) {
                                    if (t2d->last_used_frame != final_touch_stamp)
                                        t2d->last_used_frame = final_touch_stamp;
                                    lc.touch_frame = final_touch_stamp;
                                }
                                g = lc.gpu;
                                smp = lc.smp;
                                hit = true;
                            }
                        }
                    }
                    if (!hit) {
                        Texture* t = (lmt && !lmt->is_destroyed()) ? lmt : nullptr;
                        g = t ? t->gpu() : nullptr;
                        smp = t ? t->sampler() : gfx::Sampler{};
                        if (t && t->class_id == ClassID::Texture2D && static_cast<Texture2D*>(t)->tex.get() == g && g) {
                            lc.tex = t;
                            lc.gpu = g;
                            lc.smp = smp;
                            lc.tex_gen = texture_asset_state_generation();
                            lc.touch_frame = final_touch_stamp;
                        } else {
                            lc.tex = nullptr;
                            lc.gpu = nullptr;
                        }
                    }
                    resolved = true;
                    break;
                }
                default: break;
            }
        }
        if (!resolved) {
            if (tp.kind == Material::PassDrawPlan::TexPlan::LightTexture) {
                const LightBlock& lb = ambient ? *ambient : kNoLights;
                const auto* prog = tp.stage == gfx::Stage::Vertex ? fe.pc.programs.vs : fe.pc.programs.ps;
                light_texture(tp.prop, lb, prog, tp.slot, g, smp);
            } else if (final_ovr_count > 0) {
                if (const FinalActiveOvr* o = find_final_ovr(tp.prop)) {
                    Texture* bt = o->pv->texture();
                    Texture* t = (bt && !bt->is_destroyed()) ? bt : nullptr;
                    g = t ? t->gpu() : nullptr;
                    smp = t ? t->sampler() : gfx::Sampler{};
                    resolved = true;
                }
            }
            if (!resolved && tp.kind != Material::PassDrawPlan::TexPlan::LightTexture) {
                resolve_cached_tex_plan(tp, sd, mall, final_mat_tex_ver, final_global_tex_ver, final_tex_gen,
                                        final_gy_epoch, final_touch_stamp, nullptr, g, smp);
                out_g = g;
                out_smp = smp;
                return;
            }
        }
        if (!g) {
            if (!tp.default_gpu) tp.default_gpu = default_for(&sd, tp.prop);
            g = tp.default_gpu;
        }
        out_g = g;
        out_smp = smp;
    };

    const bool single_pass = !fe.reads_light_buffer && !fe.reads_normals &&
                             !base_state.stencil.enabled && !final_state.stencil.enabled &&
                             base_state.zwrite && (final_state.ztest == 7 || final_state.ztest == 3) &&
                             !offset_diff && base_state.cull == final_state.cull &&
                             base_state.depth_clip == final_state.depth_clip && !final_state.blend.enabled();

    if (normals_gpu || (!needs_targets && !separate && g_legacy_prepass_has_finals && legacy_prepass_active(cam))) {
        if (!ensure_base_plan()) return LegacyCachedResult::FallbackSlow;
        if (normals_gpu && separate) flush_legacy_prepass_fast();
        if (!normals_gpu) base_state.blend.write_mask = 0;
        legacy_prepass_begin_depth();
        submit_pass_draw_plan_with_overrides(dev, material, sd, *base, cache.base_pc, *base_plan_ptr, cam, neg_det,
                                             has_overrides ? override_props : nullptr, geometry, &base_state, ranges,
                                             range_count);

        constexpr size_t kStackCB = 16, kStackTex = 32, kStackSmp = 32;
        LegacyFinalCB stack_cbs[kStackCB];
        PreparedPass::Tex stack_tex[kStackTex];
        PreparedPass::Samp stack_smp[kStackSmp];
        static std::vector<LegacyFinalCB> heap_cbs;
        static std::vector<PreparedPass::Tex> heap_tex;
        static std::vector<PreparedPass::Samp> heap_smp;
        LegacyFinalCB* cb_out = stack_cbs;
        if (n_cb > kStackCB) {
            heap_cbs.resize(n_cb);
            cb_out = heap_cbs.data();
        }
        alignas(16) uint8_t stack_cb_pool[4096];
        static std::vector<uint8_t> heap_cb_pool;
        uint8_t* pool_ptr = stack_cb_pool;
        size_t pool_off = 0;
        if (final_patch_count > 0) {
            size_t need = 0;
            for (size_t i = 0; i < n_cb; ++i) {
                if (is_final_cb_dirty(i)) need += (final_plan.cbs[i].bytes.size() + 15u) & ~size_t(15u);
            }
            if (need > sizeof(stack_cb_pool)) {
                heap_cb_pool.resize(need);
                pool_ptr = heap_cb_pool.data();
            }
        }
        for (size_t i = 0; i < n_cb; ++i) {
            const auto& cb = final_plan.cbs[i];
            if (!is_final_cb_dirty(i)) {
                cb_out[i] = {cb.stage, cb.slot, cb.bytes.data(), uint32_t(cb.bytes.size()), cb.version};
            } else {
                const size_t sz = cb.bytes.size();
                uint8_t* dst = pool_ptr + pool_off;
                pool_off += (sz + 15u) & ~size_t(15u);
                std::memcpy(dst, cb.bytes.data(), sz);
                apply_final_cb_patches(i, dst, sz);
                cb_out[i] = {cb.stage, cb.slot, dst, uint32_t(sz), 0};
            }
        }
        PreparedPass::Tex* tex_out = stack_tex;
        if (n_tex > kStackTex) {
            heap_tex.resize(n_tex);
            tex_out = heap_tex.data();
        }
        for (size_t i = 0; i < n_tex; ++i) {
            const auto& tp = final_plan.textures[i];
            gfx::Texture* g = nullptr;
            gfx::Sampler smp{};
            resolve_one_tex(i, g, smp);
            tex_out[i] = {tp.stage, tp.slot, g, tp.sampler_slot, smp};
        }
        PreparedPass::Samp* smp_out = stack_smp;
        if (n_inline_smp > kStackSmp) {
            heap_smp.resize(n_inline_smp);
            smp_out = heap_smp.data();
        }
        for (size_t i = 0; i < n_inline_smp; ++i) {
            const auto& is = final_lay.inline_samplers[i];
            smp_out[i] = {is.stage, is.slot, is.sampler};
        }
        const LegacyFinalSubmission sub_final{fe.pc.programs.vs, fe.pc.programs.ps, final_state,
                                              cb_out,            uint32_t(n_cb),    tex_out,
                                              uint32_t(n_tex),   smp_out,           uint32_t(n_inline_smp)};
        legacy_prepass_enqueue_final_runs(sub_final, geometry, ranges, range_count);
        if (normals_gpu && separate) flush_legacy_prepass_fast();
    } else {
        flush_legacy_prepass_fast();
        if (single_pass) {
            // Single-pass PrePassFinal bypass: the compiled fragment program samples neither _LightBuffer
            // nor _CameraNormalsTexture, so fold PrePassBase's depth test/write directly into PrePassFinal.
            final_state.zwrite = true;
            final_state.ztest = base_state.ztest;
        } else {
            if (!ensure_base_plan()) return LegacyCachedResult::FallbackSlow;
            base_state.blend.write_mask = 0;
            submit_pass_draw_plan_with_overrides(dev, material, sd, *base, cache.base_pc, *base_plan_ptr, cam, neg_det,
                                                 has_overrides ? override_props : nullptr, geometry, &base_state, ranges,
                                                 range_count);
        }
        // Bind final pass resources directly without building temporary descriptor arrays.
        alignas(16) uint8_t stack_cb[4096];
        static std::vector<uint8_t> heap_cb;
        for (size_t i = 0; i < n_cb; ++i) {
            auto& cb = final_plan.cbs[i];
            if (!is_final_cb_dirty(i)) {
                dev->set_constants_borrowed(cb.stage, cb.slot, cb.bytes.data(), cb.bytes.size(), cb.version);
            } else {
                const size_t sz = cb.bytes.size();
                uint8_t* dst = stack_cb;
                if (sz > sizeof(stack_cb)) {
                    heap_cb.resize(sz);
                    dst = heap_cb.data();
                }
                std::memcpy(dst, cb.bytes.data(), sz);
                apply_final_cb_patches(i, dst, sz);
                bind_overridden_cb(dev, cb, dst, sz, final_plan.last_world_identity);
            }
        }
        for (size_t i = 0; i < n_tex; ++i) {
            const auto& tp = final_plan.textures[i];
            gfx::Texture* g = nullptr;
            gfx::Sampler smp{};
            resolve_one_tex(i, g, smp);
            dev->set_texture(tp.stage, tp.slot, g);
            if (tp.sampler_slot >= 0) dev->set_sampler(tp.stage, tp.sampler_slot, smp);
        }
        for (size_t i = 0; i < n_inline_smp; ++i) {
            const auto& is = final_lay.inline_samplers[i];
            dev->set_sampler(is.stage, is.slot, is.sampler);
        }
        static gfx::DrawCall call;
        call.vs = fe.pc.programs.vs;
        call.ps = fe.pc.programs.ps;
        call.state = final_state;
        call.attribs = geometry.attribs;
        call.attrib_count = geometry.attrib_count;
        const int sc = geometry.stream_count < 0 ? 0 : (geometry.stream_count > 16 ? 16 : geometry.stream_count);
        call.stream_count = sc;
        for (int i = 0; i < sc; ++i) call.streams[i] = geometry.streams[i];
        call.index_buffer = geometry.index_buffer;
        call.index32 = geometry.index32;
        call.topology = geometry.topology;
        call.index_count = geometry.index_count;
        call.instance_count = geometry.instance_count;
        call.first_index = geometry.first_index;
        call.base_vertex = geometry.base_vertex;
        call.uniform_buffers = geometry.uniform_buffers;
        if (geometry.vertex_source && !geometry.vertex_source->resolve(call.vs, call)) return LegacyCachedResult::Handled;
        if (ranges && range_count > 0) {
            dev->draw_indexed_ranges(call, ranges, range_count);
        } else {
            dev->draw(call);
        }
    }
    return LegacyCachedResult::Handled;
}

}  // namespace

bool detail::material_needs_legacy_prepass_targets_mask(const Material* material, uint8_t lm_mask, bool want_hdr,
                                                        bool has_lights) {
    if (!material || material->is_destroyed() || material->queue() > 2500) return false;
    if (!material->shader || material->shader->is_destroyed() || !material->shader->data) return false;
    const ShaderData& sd = *material->shader->data;
    const SubShader* sub = sd.active();
    if (!sub) return false;
    const ShaderPass *base = nullptr, *final = nullptr;
    if (!legacy_passes(*sub, base, final)) return false;
    if (base->state.zwrite.prop < 0 && base->state.zwrite.value == 0.0f) return false;

    const uint8_t mask = (want_hdr ? 1u : 0u) | uint8_t((lm_mask & 7u) << 1);
    Material::LegacyPrepassCache& cache = ensure_legacy_prepass_cache(material, sd, *sub);
    const Material::LegacyPrepassCache::FinalSlot& fe = resolve_legacy_final_slot(cache, material, sd, *final, mask);
    return fe.valid && (fe.reads_normals || (fe.reads_light_buffer && has_lights));
}

// Resolve both authored programs before committing depth. A missing final must not create an occluder.
static bool draw_legacy_prepass(const ShaderData& sd, const SubShader& sub, const Props& props,
                                const std::vector<std::string>& keywords, const DrawEnv& env,
                                const gfx::DrawCall& geometry, const std::vector<std::string>* baked_keywords) {
    const ShaderPass *base = nullptr, *final = nullptr;
    if (!legacy_passes(sub, base, final)) return false;

    std::vector<std::string> kw = baked_keywords ? *baked_keywords : keywords;
    if (!baked_keywords) kw.emplace_back("LIGHTPROBE_SH");
    if (camera_effect_format(g_current) != fmt::R8G8B8A8_UNorm) kw.emplace_back("UNITY_HDR_ON");
    const ProgramVariant* vs = select_variant(sd, final->vs, kw);
    const ProgramVariant* ps = select_variant(sd, final->ps, kw);
    if (!vs || !ps) return false;
    const PairPrograms final_pp = pair_programs(*vs, *ps);
    if (!final_pp.vs || !final_pp.ps) return false;
    // Match the fragment variant actually available after shader stripping.
    const bool hdr = std::any_of(ps->keywords.begin(), ps->keywords.end(), [&](uint16_t k) {
        return k < sd.keyword_names.size() && sd.keyword_names[k] == "UNITY_HDR_ON";
    });
    PreparedPass depth, colour;
    ScopedPendingPass pin(&depth);
    if (!prepare_pass(sd, *base, props, keywords, env, depth) || !depth.state.zwrite) return false;
    flush_opaque_forward_add_fast();

    Substitute buffer;
    buffer.prop = property_id("_LightBuffer");
    buffer.sampler.filter = gfx::Filter::Point;
    buffer.sampler.wrap_u = buffer.sampler.wrap_v = gfx::Wrap::Clamp;
    Substitute normals;
    normals.prop = property_id("_CameraNormalsTexture");
    normals.sampler = buffer.sampler;
    auto reads = [&](int32_t id) {
        return std::any_of(ps->textures.begin(), ps->textures.end(), [&](const TexBinding& t) {
            return t.prop == id && final_pp.ps->reads_texture_slot(t.slot);
        });
    };
    const bool reads_light_buffer = reads(buffer.prop);
    const bool sample_normals = reads(normals.prop);
    static std::vector<PrepassLight> lights;
    const LightBlock* ambient = prepass_lights(reads_light_buffer ? &lights : nullptr, g_legacy_shadow.light,
                                               g_legacy_spot_shadow.light, g_legacy_point_shadows.lights,
                                               g_legacy_point_shadows.count, !reads_light_buffer);
    // A directional lightmap can need the authored normal even with no realtime lights.
    if (!reads_light_buffer) lights.clear();
    const bool needs_targets = (sample_normals || !lights.empty()) && (depth.state.blend.write_mask & 14) == 14;
    if (needs_targets) {
        const LegacyTargets targets = legacy_targets(*env.cam, lights, hdr, sample_normals);
        buffer.gpu = targets.buffer;
        normals.gpu = targets.normals;
    }
    if (needs_targets && !normals.gpu) flush_legacy_prepass();
    if (!buffer.gpu) buffer.gpu = default_texture(hdr ? "black" : "white");
    if (!buffer.gpu) return false;
    Props lit = props;
    lit.sub = &buffer;
    lit.second = normals.gpu ? &normals : nullptr;

    g_lit_block = ambient;
    const bool ready = prepare_pass(sd, *final, lit, kw, env, colour);
    g_lit_block = nullptr;
    if (!ready) return false;
    const bool offset_diff = (colour.state.offset_factor != depth.state.offset_factor ||
                              colour.state.offset_units != depth.state.offset_units);
    // Stencil, exotic depth tests, and finals with a different depth bias than their base pass
    // can depend on a preceding final's side effects. In reversed Z, CompareFunction::Equal is 3,
    // CompareFunction::Less is 5 (Greater), and CompareFunction::LessEqual is 7 (GreaterEqual).
    const bool separate = depth.state.stencil.enabled || colour.state.stencil.enabled ||
                          (depth.state.ztest != 3 && depth.state.ztest != 5 && depth.state.ztest != 7) ||
                          (colour.state.ztest != 3 && colour.state.ztest != 7) ||
                          (colour.state.zwrite && offset_diff);
    const bool single_pass = !reads_light_buffer && !sample_normals &&
                             !depth.state.stencil.enabled && !colour.state.stencil.enabled &&
                             depth.state.zwrite && (colour.state.ztest == 7 || colour.state.ztest == 3) &&
                             !offset_diff && depth.state.cull == colour.state.cull &&
                             depth.state.depth_clip == colour.state.depth_clip && !colour.state.blend.enabled();
    if (normals.gpu) {
        if (separate) flush_legacy_prepass();
        submit_legacy_prepass(depth, std::move(colour), geometry);
        if (separate) flush_legacy_prepass();
    } else if (!needs_targets && !separate && legacy_prepass_active(*env.cam)) {
        // Zero-light or emissive deferred draw whose final reads neither _LightBuffer nor
        // _CameraNormalsTexture: join the open batch's depth pass without splitting it.
        depth.state.blend.write_mask = 0;
        submit_legacy_prepass(depth, std::move(colour), geometry);
    } else {
        flush_legacy_prepass();
        if (single_pass) {
            colour.state.zwrite = true;
            colour.state.ztest = depth.state.ztest;
        } else {
            depth.state.blend.write_mask = 0;
            submit_pass(depth, geometry);
        }
        submit_pass(colour, geometry);
    }
    return true;
}

static bool subshader_is_cutout(const SubShader& sub) {
    if (sub.cutout_render_type < 0) {
        int8_t v = 0;
        for (const auto& [key, value] : sub.tags) {
            if (!strcasecmp(key.c_str(), "RenderType") && !strcasecmp(value.c_str(), "TransparentCutout")) {
                v = 1;
                break;
            }
        }
        sub.cutout_render_type = v;
    }
    return sub.cutout_render_type != 0;
}

// The built-in cutout shadow fallback uses UV0 and the main texture. A material can
// retain a cutoff when switched back to opaque, so the property alone is insufficient.
static ShadowCutout shadow_cutout(const SubShader& sub, const Props& props, const std::vector<std::string>& keywords,
                                  bool dither = false) {
    bool cutout = dither || subshader_is_cutout(sub);
    if (!cutout && !keywords.empty()) {
        for (const std::string& kw : keywords) {
            if (kw == "_ALPHATEST_ON") {
                cutout = true;
                break;
            }
        }
    }
    if (!cutout) return {};

    static const int32_t main_tex = property_id("_MainTex"), st = property_id("_MainTex_ST");
    static const int32_t color = property_id("_Color"), cutoff = property_id("_Cutoff");
    ShadowCutout result;
    result.dither = dither;
    if (dither && std::find(keywords.begin(), keywords.end(), "_ALPHAPREMULTIPLY_ON") != keywords.end()) {
        // Standard preserves specular reflection as the diffuse surface fades.
        static const int32_t metallic = property_id("_Metallic");
        const auto* value = lookup(metallic, props);
        const float metal = value ? std::clamp(value->as_float(), 0.0f, 1.0f) : 0.0f;
        const float dielectric = assets::settings().active_color_space == 1 ? 0.04f : 0.2209163f;
        result.reflectivity = dielectric + (1.0f - dielectric) * metal;
    }
    Texture* t = texture_of(main_tex, props);
    if (t && t->class_id == ClassID::Cubemap) return {};
    result.texture = t ? t->gpu() : default_for(props.shader, main_tex);
    if (t) result.sampler = t->sampler();
    if (const auto* transform = lookup(st, props)) transform->copy_vec4(result.st);
    else if (const auto* tex = lookup(main_tex, props)) tex->copy_st(result.st);
    if (const auto* tint = lookup(color, props)) result.alpha = tint->vec_component(3);
    if (const auto* value = lookup(cutoff, props)) result.cutoff = value->as_float();
    return result;
}

static int16_t shadow_caster_pass_index(const SubShader& sub) {
    const uint32_t pcount = uint32_t(sub.passes.size());
    if (sub.shadow_caster_idx != -2 && sub.shadow_caster_pass_count == pcount) return sub.shadow_caster_idx;
    int16_t found = -1;
    for (size_t i = 0; i < sub.passes.size(); ++i) {
        const ShaderPass& pass = sub.passes[i];
        bool is_sc = false;
        for (const auto& t : pass.tags) {
            if (strcasecmp(t.first.c_str(), "LightMode") == 0 && strcasecmp(t.second.c_str(), "ShadowCaster") == 0) {
                is_sc = true;
                break;
            }
        }
        if (!is_sc && pass.type == 1 && pass.use_name.size() >= 13) {
            const char* tail = pass.use_name.c_str() + (pass.use_name.size() - 13);
            if (strcasecmp(tail, "/SHADOWCASTER") == 0) is_sc = true;
        }
        if (is_sc) {
            found = int16_t(i);
            break;
        }
    }
    sub.shadow_caster_idx = found;
    sub.shadow_caster_pass_count = pcount;
    return found;
}

static bool shader_has_opaque_fallback(const ShaderData& sd, const SubShader& sub) {
    if (sd.fallback.empty() || strcasecmp(sd.fallback.c_str(), "Off") == 0 ||
        strncasecmp(sd.fallback.c_str(), "Transparent/", 12) == 0)
        return false;
    for (const ShaderPass& pass : sub.passes) {
        if (pass.type == 0 && pass_drawn_by_camera(pass) &&
            (pass.state.zwrite.prop >= 0 || pass.state.zwrite.value != 0.0f))
            return true;
    }
    return false;
}

bool detail::material_has_dithered_shadow_caster(const Material* m) {
#ifdef __vita__
    // The current GXM cutout fragment only implements hard alpha tests.
    return false;
#else
    if (!m || m->is_destroyed() || !m->shader || m->shader->is_destroyed() || !m->shader->data) return false;
    const ShaderData& sd = *m->shader->data;
    if (sd.name != "Standard" || m->queue() <= 2500) return false;
    const SubShader* sub = sd.active();
    if (!sub || shadow_caster_pass_index(*sub) < 0) return false;
    bool blend = false;
    for (const auto& keyword : m->keywords) {
        if (keyword == "_ALPHABLEND_ON" || keyword == "_ALPHAPREMULTIPLY_ON") blend = true;
        // These variants need additional texture inputs or a different alpha source.
        if (keyword == "_METALLICGLOSSMAP" || keyword == "_SMOOTHNESS_TEXTURE_ALBEDO_CHANNEL_A" ||
            keyword == "_PARALLAXMAP" || keyword == "_ALPHATEST_ON") return false;
    }
    return blend;
#endif
}

bool detail::material_has_opaque_shadow_caster(const Material* m) {
    if (!m || m->is_destroyed() || !m->shader || m->shader->is_destroyed() || !m->shader->data) return false;
    const ShaderData& sd = *m->shader->data;
    const SubShader* sub = sd.active();
    if (!sub || m->queue() > 2500) return false;
    if (shadow_caster_pass_index(*sub) >= 0) return true;
    return shader_has_opaque_fallback(sd, *sub);
}

void detail::submit_mesh_shadow_draw(Mesh* mesh, int submesh, const Matrix4& world, const Matrix4* world_inv,
                                     const float* precomputed_det3, Material* material,
                                     const PropertySheet* override_props, int casting_mode,
                                     const gfx::VertexStream* skinned) {
    if (!device() || !mesh || mesh->is_destroyed() || !material || material->is_destroyed() || !material->shader ||
        material->shader->is_destroyed() || !material->shader->data)
        return;
    const bool dither = material->queue() > 2500;
    if (dither && !material_has_dithered_shadow_caster(material)) return;
    const ShaderData& sd = *material->shader->data;
    const SubShader* sub = sd.active();
    if (!sub) return;
    if (!skinned && mesh->positions_collapsed()) {
        const int topo = mesh->topology(submesh);
        if ((topo == 0 || topo == 2) && !material_may_displace_ui_vertices(material, nullptr)) return;
    }
    MeshCall mc;
    if (!mesh->geometry(submesh, mc.call, mc.attribs, skinned)) return;
    ShadowCutout cutout;
    if (subshader_is_cutout(*sub) || !material->keywords.empty()) {
        Props props{override_props, &material->props, &sd, nullptr};
        cutout = shadow_cutout(*sub, props, material->keywords, dither);
        if (dither && !cutout.texture) return;
    }
    submit_shadow_caster(world, mc.call, casting_mode, cutout, world_inv, precomputed_det3);
}

void detail::submit_camera_depth_draw(Mesh* mesh, int submesh, const Matrix4& world, const float* precomputed_det3,
                                      Material* material, const PropertySheet* override_props,
                                      const gfx::VertexStream* skinned) {
    if (!device() || !mesh || mesh->is_destroyed() || !material_has_opaque_shadow_caster(material)) return;
    const ShaderData& sd = *material->shader->data;
    const SubShader* sub = sd.active();
    if (!sub) return;
    if (!skinned && mesh->positions_collapsed()) {
        const int topo = mesh->topology(submesh);
        if ((topo == 0 || topo == 2) && !material_may_displace_ui_vertices(material, nullptr)) return;
    }
    MeshCall mc;
    if (!mesh->geometry(submesh, mc.call, mc.attribs, skinned)) return;
    const Props props{override_props, &material->props, &sd, nullptr};
    uint8_t cull = 2;  // Back
    const int16_t sc_idx = shadow_caster_pass_index(*sub);
    if (sc_idx >= 0 && sub->passes[size_t(sc_idx)].type == 0) {
        const PassState& st = sub->passes[size_t(sc_idx)].state;
        if (state_float(st.zwrite, props) == 0.0f) return;
        const int c = int(state_float(st.cull, props));
        if (c >= 0 && c <= 2) cull = uint8_t(c);
    } else {
        for (const ShaderPass& pass : sub->passes) {
            if (pass.type == 0 && pass_drawn_by_camera(pass)) {
                if (state_float(pass.state.zwrite, props) == 0.0f) return;
                const int c = int(state_float(pass.state.cull, props));
                if (c >= 0 && c <= 2) cull = uint8_t(c);
                break;
            }
        }
    }
    ShadowCutout cutout;
    if (subshader_is_cutout(*sub) || !material->keywords.empty()) {
        cutout = shadow_cutout(*sub, props, material->keywords);
    }
    submit_depth_only_draw(world, mc.call, cull, cutout, precomputed_det3);
}

bool submit_legacy_particle_draw(Material* material, const PropertySheet& overrides, const gfx::DrawCall& call) {
    sync_deferred_blit_for_draw();
    if (!device() || !material || material->is_destroyed() || !material->shader || material->shader->is_destroyed() ||
        !material->shader->data)
        return false;
    const ShaderData& sd = *material->shader->data;
    const SubShader* sub = sd.active();
    if (!sub) return false;
    if (draw_plan_enabled()) {
        const LegacyCachedResult r = draw_legacy_prepass_cached(material, sd, *sub, Matrix4::identity(), call, nullptr,
                                                                nullptr, 0, &overrides);
        if (r == LegacyCachedResult::Handled) return true;
        if (r == LegacyCachedResult::NotLegacy) return false;
    }
    const Props props{&overrides, &material->props, &sd, nullptr};
    const auto* keywords = merge_keywords(material->keywords, nullptr);
    return draw_legacy_prepass(sd, *sub, props, *keywords, make_env(Matrix4::identity()), call, nullptr);
}

namespace {

// Fast PassDrawPlan submission for lightmapped Forward meshes (1..4 camera passes, ForwardBase +
// ForwardAdd and/or Unlit), supporting both MaterialPropertyBlock overrides and static-batched runs.
// Strict-Less ForwardAdd suppression requires proof that Base and Add produce identical clip-space
// positions: either an active VertexSource confirms the same position path, or both passes share the
// exact same vertex program handle (never assume identical positions for distinct rigid VS programs).
inline bool same_opaque_add_position_path(const gfx::DrawCall& call, const gfx::Program* base_vs,
                                          const gfx::Program* add_vs) {
    if (!base_vs || !add_vs) return false;
    if (call.vertex_source)
        return call.vertex_source->same_position_path(const_cast<gfx::Program*>(base_vs),
                                                      const_cast<gfx::Program*>(add_vs));
    return base_vs == add_vs;
}

bool try_submit_forward_lightmap_pass_plan(Material* material, const ShaderData& sd, const SubShader& sub,
                                           const Matrix4& world, const gfx::DrawCall& call,
                                           const PropertySheet* override_props, const Renderer* renderer,
                                           const BakedLightmap& map, const gfx::DrawIndexRange* ranges,
                                           size_t range_count, detail::TransformWorldCache* tcache, uint32_t world_idx,
                                           Mesh* rigid_mesh = nullptr, int rigid_submesh = -1) {
    gfx::Device* dev = device();
    if (!dev || !draw_plan_enabled() || !map.color) return false;

    if (!material->pass_cache_) material->pass_cache_ = std::make_unique<Material::PassCaches>();
    auto& flm_ptr = material->pass_cache_->forward_lightmap;
    if (!flm_ptr) flm_ptr.reset(new Material::ForwardLightmapCache());
    Material::ForwardLightmapCache& flm = *flm_ptr;
    const uint64_t ggen = global_keywords_generation();
    const uint32_t pcount = uint32_t(sub.passes.size());
    bool flm_stale = (flm.dev != dev || flm.shader_id != material->shader->instance_id || flm.sd != &sd ||
                      flm.sub != &sub || flm.global_kw_gen != ggen || flm.mat_kw_ver != material->keywords_version ||
                      flm.mat_kw_count != material->keywords.size() || flm.pass_count != pcount);
    if (!flm_stale && flm.valid) {
        for (uint8_t pi = 0; pi < flm.count; ++pi) {
            const ShaderPass& pass = sub.passes[size_t(flm.pass_idx[pi])];
            if (pass.vs.cache.get() != flm.pass_vs_cache[pi] || pass.ps.cache.get() != flm.pass_ps_cache[pi] ||
                pass.vs.variants.size() != flm.pass_vs_n[pi] || pass.ps.variants.size() != flm.pass_ps_n[pi]) {
                flm_stale = true;
                break;
            }
        }
    }
    if (flm_stale) {
        flm = Material::ForwardLightmapCache{};
        flm.dev = dev;
        flm.shader_id = material->shader->instance_id;
        flm.sd = &sd;
        flm.sub = &sub;
        flm.global_kw_gen = ggen;
        flm.mat_kw_ver = material->keywords_version;
        flm.mat_kw_count = material->keywords.size();
        flm.pass_count = pcount;
        const bool dev_grabs = dev->grabs();
        bool ok = true;
        int n_drawn = 0;
        int grab_idx = -1;
        for (size_t i = 0; i < sub.passes.size(); ++i) {
            const ShaderPass& pass = sub.passes[i];
            if (!pass_drawn_by_camera(pass)) continue;
            if (pass.type == 2) {
                if (!dev_grabs) continue;
                if (grab_idx < 0 && n_drawn == 0) {
                    grab_idx = int(i);
                    continue;
                }
                ok = false;
                break;
            }
            if (pass.type != 0 || n_drawn >= Material::ForwardLightmapCache::kMaxPasses) {
                ok = false;
                break;
            }
            flm.pass_idx[n_drawn] = int16_t(i);
            flm.is_forward_base[n_drawn] = (light_mode_of(pass) == LightMode::ForwardBase);
            flm.pass_vs_cache[n_drawn] = pass.vs.cache.get();
            flm.pass_ps_cache[n_drawn] = pass.ps.cache.get();
            flm.pass_vs_n[n_drawn] = pass.vs.variants.size();
            flm.pass_ps_n[n_drawn] = pass.ps.variants.size();
            ++n_drawn;
        }
        if (ok && n_drawn >= 1 && (grab_idx < 0 || n_drawn == 1)) {
            flm.count = uint8_t(n_drawn);
            flm.grab_pass_index = int16_t(grab_idx);
            const ShaderPass* add = add_pass_of(sub);
            flm.add_pass_index = add ? int16_t(add - sub.passes.data()) : int16_t(-1);
            flm.valid = true;
        }
    }
    if (!flm.valid) return false;

    const bool dir_lm = (map.mode == 1 && map.direction != nullptr);
    const bool shadow_mask = (map.shadow_mask != nullptr);
    const uint8_t lm_mask = (dir_lm ? 1u : 0u) | (shadow_mask ? 2u : 0u);
    if (!flm.masks[lm_mask]) flm.masks[lm_mask] = std::make_unique<Material::ForwardLightmapCache::MaskSlot>();
    auto& mslot = *flm.masks[lm_mask];

    const bool world_is_identity = (tcache != nullptr && world_idx != detail::TransformWorldCache::kInvalid)
                                       ? tcache->is_identity_at(world_idx)
                                       : world.is_identity();
    const CamEnv& cur_cam = current_cam_env();
    DrawMatrixScratch scratch;
    scratch.tcache = tcache;
    scratch.world_idx = world_idx;
    const LegacyPrepassIds& ids = legacy_prepass_ids();

    bool any_forward_base = false;
    for (uint8_t pi = 0; pi < flm.count; ++pi) {
        if (flm.is_forward_base[pi]) {
            any_forward_base = true;
            break;
        }
    }
    const ObjectLights* ol_ptr = any_forward_base ? &object_lights(OnePassLightMode::Off) : nullptr;

    auto refresh_lm_index = [&](Material::ForwardLightmapCache::PassSlot& pslot, Material::PassDrawPlan& plan) {
        if (pslot.indexed_plan_gen == plan.build_gen && pslot.index) return;
        pslot.indexed_plan_gen = plan.build_gen;
        pslot.has_unsupported_override = false;
        pslot.has_any_lm_tex = false;
        pslot.has_last_lm = false;
        pslot.last_lm_plan_gen = 0;
        auto idx_ptr = std::make_shared<Material::ForwardLightmapCache::LmIndex>();
        idx_ptr->tex_override_kind.assign(plan.textures.size(), Material::ForwardLightmapCache::LmNone);

        auto is_active_lm_tex = [&](int32_t prop) {
            return prop == ids.lm_color || (dir_lm && prop == ids.lm_dir) || (shadow_mask && prop == ids.lm_mask);
        };
        for (const auto& tp : plan.texel_patches) {
            if (is_active_lm_tex(tp.base_prop)) {
                pslot.has_unsupported_override = true;
                break;
            }
        }
        const auto& lay = *plan.layout;
        if (!pslot.has_unsupported_override) {
            for (int32_t sp : lay.state_props) {
                if (ids.is_lm_prop(sp)) {
                    pslot.has_unsupported_override = true;
                    break;
                }
            }
        }
        if (!pslot.has_unsupported_override) {
            for (const auto& pe : lay.param_index) {
                if (pe.prop == ids.lm_st && pe.derived_kind == 0) {
                    idx_ptr->lm_st_slots.push_back({pe.cb_idx, pe.cp});
                } else if (pe.prop == ids.lm_hdr && pe.derived_kind == 0) {
                    idx_ptr->lm_hdr_slots.push_back({pe.cb_idx, pe.cp});
                } else if (pe.prop == ids.lm_color && pe.derived_kind == Derived::HDR) {
                    // Handled directly via ids.lm_hdr (derived_kind == 0) above.
                } else if (pe.derived_kind != 0 && is_active_lm_tex(pe.prop)) {
                    pslot.has_unsupported_override = true;
                    break;
                } else if (pe.derived_kind == 0 && is_active_lm_tex(pe.prop)) {
                    pslot.has_unsupported_override = true;
                    break;
                }
            }
        }
        if (!pslot.has_unsupported_override) {
            for (size_t i = 0; i < plan.textures.size(); ++i) {
                const int32_t prop = plan.textures[i].prop;
                uint8_t ovr = Material::ForwardLightmapCache::LmNone;
                if (prop == ids.lm_color) ovr = Material::ForwardLightmapCache::LmColor;
                else if (dir_lm && prop == ids.lm_dir) ovr = Material::ForwardLightmapCache::LmDir;
                else if (shadow_mask && prop == ids.lm_mask) ovr = Material::ForwardLightmapCache::LmMask;
                idx_ptr->tex_override_kind[i] = ovr;
                if (ovr != Material::ForwardLightmapCache::LmNone) pslot.has_any_lm_tex = true;
            }
        }
        pslot.index = std::move(idx_ptr);
    };

    // Resolve and validate every camera pass before flushing or emitting any draw so an
    // unsupported lightmap override (e.g. unity_Lightmap_TexelSize) falls back cleanly.
    Material::PassDrawPlan* plans[Material::ForwardLightmapCache::kMaxPasses]{};
    const CamEnv* cam_ptrs[Material::ForwardLightmapCache::kMaxPasses]{};
    for (uint8_t pi = 0; pi < flm.count; ++pi) {
        auto& pslot = mslot.passes[pi];
        const ShaderPass& pass = sub.passes[size_t(flm.pass_idx[pi])];
        if (pslot.resolved && pslot.valid &&
            (pslot.pc.vs->program.get() != pslot.resolved_vs_prog ||
             pslot.pc.ps->program.get() != pslot.resolved_ps_prog)) {
            pslot = Material::ForwardLightmapCache::PassSlot{};
        }
        if (!pslot.resolved) {
            pslot.resolved = true;
            static std::vector<std::string> kw;
            kw.assign(material->keywords.begin(), material->keywords.end());
            kw.emplace_back("LIGHTMAP_ON");
            if (dir_lm) kw.emplace_back("DIRLIGHTMAP_COMBINED");
            if (shadow_mask) kw.emplace_back("SHADOWS_SHADOWMASK");
            if (flm.is_forward_base[pi]) kw.emplace_back("DIRECTIONAL");
            const ProgramVariant* vs = select_variant(sd, pass.vs, kw);
            const ProgramVariant* ps = select_variant(sd, pass.ps, kw);
            if (vs && ps) {
                PairPrograms pp = pair_programs(*vs, *ps);
                if (pp.vs && pp.ps) {
                    pslot.pc.vs = vs;
                    pslot.pc.ps = ps;
                    pslot.pc.programs = pp;
                    pslot.pc.vs_channel_mask = compute_vs_channel_mask(pp.vs);
                    pslot.pc.single_pass_index = flm.pass_idx[pi];
                    pslot.pc.valid_single_pass = true;
                    pslot.pc.lit = flm.is_forward_base[pi];
                    pslot.resolved_vs_prog = vs->program.get();
                    pslot.resolved_ps_prog = ps->program.get();
                    pslot.valid = true;
                }
            }
        }
        if (!pslot.valid) continue;
        g_lit_block = flm.is_forward_base[pi] ? ol_ptr->base : nullptr;
        Material::PassDrawPlan& plan = ensure_and_update_pass_draw_plan(
            material, sd, pass, pslot.pc, DrawPlanKind::Direct, world, world_is_identity, cam_ptrs[pi], &scratch,
            &cur_cam);
        g_lit_block = nullptr;
        plans[pi] = &plan;
        refresh_lm_index(pslot, plan);
        if (pslot.has_unsupported_override) return false;
    }

    flush_legacy_prepass_fast();
    const bool has_overrides = (override_props && !override_props->all().empty());
    bool defer_lm_add = false;
    Material::PassCache* lm_add_entries[int(AddKind::Count)] = {};
    uint8_t lm_add_write_masks[int(AddKind::Count)] = {};
    uint16_t lm_add_occluded = 0u;
    const bool want_lm_defer = opaque_forward_add_can_defer();
    const bool check_lm_defer = want_lm_defer || detail::g_opaque_fwdadd_has_pending;
    if (check_lm_defer) {
        bool safe_in_opaque_run = false;
        if (flm.count == 1 && flm.grab_pass_index < 0 && !has_overrides && material->queue() <= 2500 &&
            !g_stencil_override && mslot.passes[0].valid && plans[0]) {
            const gfx::PipelineState& base_st = plans[0]->base_state;
            const gfx::Program* base_ps = mslot.passes[0].pc.programs.ps;
            if (is_safe_opaque_base_state(base_st, base_ps)) {
                const uint8_t base_wm = gfx::draw_blend(base_ps, base_st.blend).write_mask;
                if (!detail::g_opaque_fwdadd_has_pending ||
                    (g_opaque_fwdadd_batch.pending_write_mask & ~base_wm) == 0) {
                    safe_in_opaque_run = true;
                    if (flm.is_forward_base[0] && ol_ptr && ol_ptr->add_count > 0 && flm.add_pass_index >= 0) {
                        const ShaderPass& add_pass = sub.passes[size_t(flm.add_pass_index)];
                        Material::LitPasses& lp = lit_passes(material, sd, &sub, flm.pass_idx[0]);
                        uint16_t seen_kinds = 0u;
                        bool all_adds_safe = true;
                        for (uint32_t li = 0; li < ol_ptr->add_count; ++li) {
                            const int ak = int(forward_kind(*ol_ptr, li, material));
                            const uint16_t bit = uint16_t(1u << ak);
                            if (seen_kinds & bit) continue;
                            seen_kinds |= bit;
                            Material::PassCache* a = lit_entry(lp, material, sd, &sub, 2 + ak);
                            lm_add_entries[ak] = a;
                            if (!a || !a->programs.vs || !a->programs.ps) continue;
                            const gfx::PipelineState& add_st =
                                ensure_pass_draw_plan_state(material, sd, add_pass, *a, DrawPlanKind::Direct);
                            const Material::PassDrawPlan* ap = a->plan_direct.get();
                            const bool add_reads_lm =
                                !ap || ap->reads_prop(ids.lm_color) || ap->reads_prop(ids.lm_st) ||
                                ap->reads_prop(ids.lm_hdr) || (dir_lm && ap->reads_prop(ids.lm_dir)) ||
                                (shadow_mask && ap->reads_prop(ids.lm_mask));
                            if (add_reads_lm) {
                                all_adds_safe = false;
                                break;
                            }
                            const bool same_pos_path =
                                same_opaque_add_position_path(call, mslot.passes[0].pc.programs.vs, a->programs.vs);
                            if (want_lm_defer && same_pos_path &&
                                is_strictly_occluded_opaque_add_state(add_st, a->programs.ps, base_st, base_ps)) {
                                lm_add_occluded |= bit;
                                continue;
                            }
                            if (!is_safe_opaque_add_state(add_st, a->programs.ps, base_st, base_ps)) {
                                all_adds_safe = false;
                                break;
                            }
                            lm_add_write_masks[ak] = gfx::draw_blend(a->programs.ps, add_st.blend).write_mask;
                        }
                        if (!all_adds_safe) {
                            safe_in_opaque_run = false;
                        } else if (want_lm_defer) {
                            defer_lm_add = true;
                        }
                    }
                }
            }
        }
        if (!safe_in_opaque_run) flush_opaque_forward_add_fast();
    }
    if (flm.grab_pass_index >= 0) {
        grab(sub.passes[size_t(flm.grab_pass_index)]);
        // grab() updates _GrabTexture in global_properties(); refresh plan globals so CBs see it.
        for (uint8_t pi = 0; pi < flm.count; ++pi) {
            auto& pslot = mslot.passes[pi];
            if (!pslot.valid) continue;
            const ShaderPass& pass = sub.passes[size_t(flm.pass_idx[pi])];
            g_lit_block = flm.is_forward_base[pi] ? ol_ptr->base : nullptr;
            Material::PassDrawPlan& plan = ensure_and_update_pass_draw_plan(
                material, sd, pass, pslot.pc, DrawPlanKind::Direct, world, world_is_identity, cam_ptrs[pi], &scratch,
                &cur_cam);
            g_lit_block = nullptr;
            plans[pi] = &plan;
            refresh_lm_index(pslot, plan);
            if (pslot.has_unsupported_override) return false;
        }
    }

    float atlas[4], hdr_params[4];
    compute_lightmap_uniforms(map, renderer, atlas, hdr_params);
    const bool neg_det = world_has_neg_det(world, world_is_identity, &scratch);
    const auto& mall = material->props.all();
    const uint64_t mat_tex_ver = material->props.texture_version();
    std::optional<NormalFallback> fallback;
    uint8_t lm_need_nt_mask = 0u;
    if (any_forward_base) {
        for (uint8_t pi = 0; pi < flm.count; ++pi) {
            if (flm.is_forward_base[pi] && mslot.passes[pi].valid)
                lm_need_nt_mask |= uint8_t((mslot.passes[pi].pc.vs_channel_mask >> 1) & 3u);
        }
        if (ol_ptr && ol_ptr->add_count > 0 && flm.add_pass_index >= 0) {
            if (defer_lm_add) {
                for (int ak = 0; ak < int(AddKind::Count); ++ak) {
                    if (lm_add_entries[ak])
                        lm_need_nt_mask |= uint8_t((lm_add_entries[ak]->vs_channel_mask >> 1) & 3u);
                }
            } else {
                lm_need_nt_mask = 3u;
            }
        }
    }
    const gfx::DrawCall* lit_call = any_forward_base ? &with_default_normals(call, fallback, lm_need_nt_mask) : nullptr;

    for (uint8_t pi = 0; pi < flm.count; ++pi) {
        auto& pslot = mslot.passes[pi];
        const ShaderPass& pass = sub.passes[size_t(flm.pass_idx[pi])];
        const gfx::DrawCall& draw_geom = flm.is_forward_base[pi] ? *lit_call : call;
        bool base_submitted = false;
        if (pslot.valid) {
            Material::PassDrawPlan& plan = *plans[pi];
            const auto& lm_idx = *pslot.index;
            const CamEnv& cam = cam_ptrs[pi] ? *cam_ptrs[pi] : cur_cam;
            g_lit_block = flm.is_forward_base[pi] ? ol_ptr->base : nullptr;
            g_light_scissor_active = false;

            // Patch unity_LightmapST / unity_Lightmap_HDR into plan CBs only when values change or
            // when a plan rebuild / material-value / global-value update could have overwritten them
            // (per-draw world matrix updates never touch lightmap slots). Split ST from HDR so VS-only
            // lightmap atlas offsets never bump PS CB versions.
            if (!lm_idx.lm_st_slots.empty() || !lm_idx.lm_hdr_slots.empty()) {
                const bool plan_overwrote =
                    pslot.last_lm_plan_gen != plan.build_gen || pslot.last_lm_mat_ver != plan.mat_props_ver ||
                    pslot.last_lm_global_ver != plan.global_write_gen;
                const bool need_st = !lm_idx.lm_st_slots.empty() &&
                                     (plan_overwrote || !pslot.has_last_lm ||
                                      std::memcmp(pslot.last_lm_st, atlas, sizeof atlas) != 0);
                const bool need_hdr = !lm_idx.lm_hdr_slots.empty() &&
                                      (plan_overwrote || !pslot.has_last_lm ||
                                       std::memcmp(pslot.last_lm_hdr, hdr_params, sizeof hdr_params) != 0);
                if (need_st || need_hdr) {
                    uint32_t touched_mask = 0;
                    if (need_st) {
                        for (const auto& s : lm_idx.lm_st_slots) {
                            auto& cb = plan.cbs[s.cb_idx];
                            write_fast_vec(*s.cp, atlas, cb.bytes.data(), cb.bytes.size());
                            if (s.cb_idx < 32) touched_mask |= (1u << s.cb_idx);
                            else plan.bump_cb(s.cb_idx, next_cb_version());
                        }
                        std::memcpy(pslot.last_lm_st, atlas, sizeof atlas);
                    }
                    if (need_hdr) {
                        for (const auto& s : lm_idx.lm_hdr_slots) {
                            auto& cb = plan.cbs[s.cb_idx];
                            write_fast_vec(*s.cp, hdr_params, cb.bytes.data(), cb.bytes.size());
                            if (s.cb_idx < 32) touched_mask |= (1u << s.cb_idx);
                            else plan.bump_cb(s.cb_idx, next_cb_version());
                        }
                        std::memcpy(pslot.last_lm_hdr, hdr_params, sizeof hdr_params);
                    }
                    while (touched_mask) {
                        const uint32_t bit = uint32_t(__builtin_ctz(touched_mask));
                        touched_mask &= touched_mask - 1u;
                        plan.bump_cb(bit, next_cb_version());
                    }
                    pslot.last_lm_plan_gen = plan.build_gen;
                    pslot.last_lm_mat_ver = plan.mat_props_ver;
                    pslot.last_lm_global_ver = plan.global_write_gen;
                    pslot.has_last_lm = true;
                }
            }

            // Collect active unshadowed MaterialPropertyBlock overrides for this pass.
            struct LmActiveOvr {
                int32_t prop = -1;
                const PropValue* pv = nullptr;
            };
            constexpr size_t kStackOvr = 16;
            LmActiveOvr stack_ovrs[kStackOvr];
            static std::vector<LmActiveOvr> heap_ovrs;
            LmActiveOvr* ovrs = stack_ovrs;
            size_t ovr_count = 0;
            bool using_heap = false;
            bool any_state_ovr = false;
            if (has_overrides) {
                for (const auto& kv : override_props->all()) {
                    const int32_t pid = kv.first;
                    if (pid == ids.lm_color || pid == ids.lm_st || pid == ids.lm_hdr ||
                        (dir_lm && pid == ids.lm_dir) || (shadow_mask && pid == ids.lm_mask)) {
                        continue;
                    }
                    if (!plan.reads_prop(pid)) continue;
                    const LmActiveOvr o{pid, &kv.second};
                    if (!using_heap) {
                        if (ovr_count < kStackOvr) {
                            stack_ovrs[ovr_count++] = o;
                        } else {
                            heap_ovrs.assign(stack_ovrs, stack_ovrs + ovr_count);
                            heap_ovrs.push_back(o);
                            ovrs = heap_ovrs.data();
                            ovr_count = heap_ovrs.size();
                            using_heap = true;
                        }
                    } else {
                        heap_ovrs.push_back(o);
                        ovrs = heap_ovrs.data();
                        ovr_count = heap_ovrs.size();
                    }
                    if (plan.reads_state_prop(pid)) any_state_ovr = true;
                }
            }
            auto find_ovr = [&](int32_t pid) -> const LmActiveOvr* {
                for (size_t i = 0; i < ovr_count; ++i)
                    if (ovrs[i].prop == pid) return &ovrs[i];
                return nullptr;
            };

            struct LmPatchOp {
                uint16_t cb_idx;
                uint8_t derived_kind;
                const CBParam* cp;
                const LmActiveOvr* ovr;
            };
            constexpr size_t kStackPatches = 32;
            LmPatchOp stack_patches[kStackPatches];
            static std::vector<LmPatchOp> heap_patches;
            LmPatchOp* patches = stack_patches;
            size_t patch_count = 0;
            bool patches_heap = false;
            uint64_t dirty_cb_mask = 0;
            const size_t n_cbs = plan.cbs.size();
            static std::vector<uint8_t> dirty_cb_big;
            const auto& lay = *plan.layout;
            if (ovr_count > 0) {
                if (n_cbs > 64) dirty_cb_big.assign(n_cbs, 0);
                const auto& pidx = lay.param_index;
                for (size_t oi = 0; oi < ovr_count; ++oi) {
                    const LmActiveOvr& o = ovrs[oi];
                    auto it = std::lower_bound(
                        pidx.begin(), pidx.end(), o.prop,
                        [](const Material::PassDrawPlan::ParamEntry& e, int32_t p) { return e.prop < p; });
                    for (; it != pidx.end() && it->prop == o.prop; ++it) {
                        if (it->derived_kind != Derived::None &&
                            (find_ovr(it->cp->prop) != nullptr || global_properties().find(it->cp->prop) != nullptr))
                            continue;
                        if (it->cb_idx < 64) dirty_cb_mask |= (uint64_t(1) << it->cb_idx);
                        else dirty_cb_big[it->cb_idx] = 1;
                        const LmPatchOp op{it->cb_idx, it->derived_kind, it->cp, &o};
                        if (!patches_heap) {
                            if (patch_count < kStackPatches) {
                                stack_patches[patch_count++] = op;
                                continue;
                            }
                            heap_patches.assign(stack_patches, stack_patches + patch_count);
                            patches_heap = true;
                        }
                        heap_patches.push_back(op);
                        patches = heap_patches.data();
                        patch_count = heap_patches.size();
                    }
                }
            }
            auto is_cb_dirty = [&](size_t ci) -> bool {
                if (patch_count == 0) return false;
                return ci < 64 ? ((dirty_cb_mask >> ci) & 1ull) != 0 : dirty_cb_big[ci] != 0;
            };

            alignas(16) uint8_t stack_cb[4096];
            static std::vector<uint8_t> heap_cb;
            const uint64_t cur_tex_gen = plan.textures.empty() ? 0ull : texture_asset_state_generation();
            const uint64_t global_tex_ver = plan.textures.empty() ? 0ull : global_properties().texture_version();
            const uint64_t cur_gy_epoch = plan.textures.empty() ? 0ull : texture_asset_retire_epoch();
            const uint32_t touch_stamp = plan.textures.empty() ? 0u : (uint32_t(frame_number()) + 1u);

            auto bind_stage = [&](size_t cb_lo, size_t cb_hi, size_t txl_lo, size_t txl_hi, size_t tex_lo,
                                  size_t tex_hi, size_t smp_lo, size_t smp_hi) {
                for (size_t i = txl_lo; i < txl_hi; ++i) {
                    auto& tp = plan.texel_patches[i];
                    if (ovr_count > 0 && (find_ovr(tp.base_prop) != nullptr || find_ovr(tp.cp->prop) != nullptr))
                        continue;
                    Texture* t = nullptr;
                    if (tp.mat_idx >= 0) {
                        Texture* bt = mall[size_t(tp.mat_idx)].second.texture();
                        t = (bt && !bt->is_destroyed()) ? bt : nullptr;
                    } else if (const PropValue* gv = global_properties().find(tp.base_prop)) {
                        Texture* bt = gv->texture();
                        t = (bt && !bt->is_destroyed()) ? bt : nullptr;
                    }
                    int iw = 4, ih = 4;
                    if (t) t->sampled_size(iw, ih);
                    if (tp.last_w != iw || tp.last_h != ih) {
                        const float w = float(iw), h = float(ih);
                        const float v[4] = {1.0f / w, 1.0f / h, w, h};
                        auto& cb = plan.cbs[tp.cb_idx];
                        write_fast_vec(*tp.cp, v, cb.bytes.data(), cb.bytes.size());
                        plan.bump_cb(tp.cb_idx, next_cb_version());
                        tp.last_w = iw;
                        tp.last_h = ih;
                    }
                }
                for (size_t i = cb_lo; i < cb_hi; ++i) {
                    auto& cb = plan.cbs[i];
                    if (!is_cb_dirty(i)) {
                        dev->set_constants_borrowed(cb.stage, cb.slot, cb.bytes.data(), cb.bytes.size(), cb.version);
                        continue;
                    }
                    const size_t sz = cb.bytes.size();
                    uint8_t* dst = stack_cb;
                    if (sz > sizeof(stack_cb)) {
                        heap_cb.resize(sz);
                        dst = heap_cb.data();
                    }
                    std::memcpy(dst, cb.bytes.data(), sz);
                    for (size_t j = 0; j < patch_count; ++j) {
                        const LmPatchOp& op = patches[j];
                        if (op.cb_idx != i) continue;
                        apply_param_override_patch(op.derived_kind, *op.cp, *op.ovr->pv, dst, sz);
                    }
                    bind_overridden_cb(dev, cb, dst, sz, plan.last_world_identity);
                }
                for (size_t i = tex_lo; i < tex_hi; ++i) {
                    auto& tp = plan.textures[i];
                    if (tp.kind == Material::PassDrawPlan::TexPlan::LightTexture) {
                        bind_plan_light_texture(dev, sd, tp, pslot.pc.programs);
                        continue;
                    }
                    gfx::Texture* g = nullptr;
                    gfx::Sampler smp{};
                    bool resolved = false;
                    if (pslot.has_any_lm_tex) {
                        Texture* lmt = nullptr;
                        int lm_slot_idx = -1;
                        switch (lm_idx.tex_override_kind[i]) {
                            case Material::ForwardLightmapCache::LmColor:
                                lmt = map.color;
                                lm_slot_idx = 0;
                                resolved = true;
                                break;
                            case Material::ForwardLightmapCache::LmDir:
                                lmt = map.direction;
                                lm_slot_idx = 1;
                                resolved = true;
                                break;
                            case Material::ForwardLightmapCache::LmMask:
                                lmt = map.shadow_mask;
                                lm_slot_idx = 2;
                                resolved = true;
                                break;
                            default: break;
                        }
                        if (resolved) {
                            auto& lc = pslot.lm_tex_cache[lm_slot_idx];
                            bool hit = false;
                            if (lmt && !lmt->is_destroyed() && lc.tex == lmt && lc.tex_gen == cur_tex_gen && lc.gpu) {
                                if (lmt->class_id == ClassID::Texture2D) {
                                    auto* t2d = static_cast<Texture2D*>(lmt);
                                    if (!t2d->dirty && !t2d->cold_evicted && t2d->pack_source < 0 &&
                                        t2d->tex.get() == lc.gpu) {
                                        if (lc.touch_frame != touch_stamp) {
                                            if (t2d->last_used_frame != touch_stamp) t2d->last_used_frame = touch_stamp;
                                            lc.touch_frame = touch_stamp;
                                        }
                                        g = lc.gpu;
                                        smp = lc.smp;
                                        hit = true;
                                    }
                                }
                            }
                            if (!hit) {
                                Texture* t = (lmt && !lmt->is_destroyed()) ? lmt : nullptr;
                                g = t ? t->gpu() : nullptr;
                                smp = t ? t->sampler() : gfx::Sampler{};
                                if (t && t->class_id == ClassID::Texture2D && static_cast<Texture2D*>(t)->tex.get() == g &&
                                    g) {
                                    lc.tex = t;
                                    lc.gpu = g;
                                    lc.smp = smp;
                                    lc.tex_gen = texture_asset_state_generation();
                                    lc.touch_frame = touch_stamp;
                                } else {
                                    lc.tex = nullptr;
                                    lc.gpu = nullptr;
                                }
                            }
                        }
                    }
                    if (!resolved && ovr_count > 0) {
                        if (const LmActiveOvr* o = find_ovr(tp.prop)) {
                            Texture* bt = o->pv->texture();
                            Texture* t = (bt && !bt->is_destroyed()) ? bt : nullptr;
                            g = t ? t->gpu() : nullptr;
                            smp = t ? t->sampler() : gfx::Sampler{};
                            resolved = true;
                        }
                    }
                    if (resolved) {
                        if (!g) {
                            if (!tp.default_gpu) tp.default_gpu = default_for(&sd, tp.prop);
                            g = tp.default_gpu;
                        }
                    } else {
                        resolve_cached_tex_plan(tp, sd, mall, mat_tex_ver, global_tex_ver, cur_tex_gen, cur_gy_epoch, touch_stamp, nullptr, g, smp);
                    }
                    dev->set_texture(tp.stage, tp.slot, g);
                    if (tp.sampler_slot >= 0) dev->set_sampler(tp.stage, tp.sampler_slot, smp);
                }
                for (size_t i = smp_lo; i < smp_hi; ++i) {
                    const auto& is = lay.inline_samplers[i];
                    dev->set_sampler(is.stage, is.slot, is.sampler);
                }
            };
            bind_stage(0, lay.vs_cb_count, 0, lay.vs_texel_count, 0, lay.vs_tex_count, 0, lay.vs_smp_count);
            bind_stage(lay.vs_cb_count, plan.cbs.size(), lay.vs_texel_count, plan.texel_patches.size(),
                       lay.vs_tex_count, plan.textures.size(), lay.vs_smp_count, lay.inline_samplers.size());

            static gfx::DrawCall geometry;
            geometry.vs = pslot.pc.programs.vs;
            geometry.ps = pslot.pc.programs.ps;
            if (any_state_ovr) {
                const Props state_props{override_props, &material->props, &sd, nullptr};
                geometry.state = resolve_state(pass.state, state_props, cam.into_texture ^ neg_det);
            } else {
                geometry.state = plan.base_state;
                geometry.state.front_ccw = cam.into_texture ^ neg_det;
            }
            if (g_light_scissor_active) geometry.state.scissor = true;
            if (g_stencil_override || g_reserved_stencil_bits) {
                apply_engine_stencil(geometry.state, g_stencil_override, g_reserved_stencil_bits);
            }
            geometry.attribs = draw_geom.attribs;
            geometry.attrib_count = draw_geom.attrib_count;
            const int sc = draw_geom.stream_count < 0 ? 0 : (draw_geom.stream_count > 16 ? 16 : draw_geom.stream_count);
            geometry.stream_count = sc;
            for (int i = 0; i < sc; ++i) geometry.streams[i] = draw_geom.streams[i];
            geometry.index_buffer = draw_geom.index_buffer;
            geometry.index32 = draw_geom.index32;
            geometry.topology = draw_geom.topology;
            geometry.index_count = draw_geom.index_count;
            geometry.instance_count = draw_geom.instance_count;
            geometry.first_index = draw_geom.first_index;
            geometry.base_vertex = draw_geom.base_vertex;
            geometry.uniform_buffers = draw_geom.uniform_buffers;
            if (!draw_geom.vertex_source || draw_geom.vertex_source->resolve(geometry.vs, geometry)) {
                base_submitted = (ranges && range_count > 0)
                                     ? dev->draw_indexed_ranges(geometry, ranges, range_count)
                                     : dev->draw_checked(geometry);
            }
            g_lit_block = nullptr;
        }

        // Emit realtime ForwardAdd passes for this ForwardBase pass (uses unbaked keywords + light kind).
        if (flm.is_forward_base[pi] && ol_ptr && ol_ptr->add_count > 0 && flm.add_pass_index >= 0) {
            const ShaderPass& add_pass = sub.passes[size_t(flm.add_pass_index)];
            const uint16_t active_lm_occluded = (pi == 0 && want_lm_defer && base_submitted) ? lm_add_occluded : 0u;
            const bool can_defer_now = defer_lm_add && base_submitted;
            if (!can_defer_now && defer_lm_add) flush_opaque_forward_add_fast();
            if (can_defer_now) {
                uint32_t geometry = UINT32_MAX;
                for (uint32_t li = 0; li < ol_ptr->add_count; ++li) {
                    bool clipped = false;
                    gfx::Viewport sc_rect{};
                    if (!compute_forward_add_scissor(*ol_ptr, li, cur_cam, clipped, sc_rect)) continue;
                    const int ak = int(forward_kind(*ol_ptr, li, material));
                    if (active_lm_occluded & uint16_t(1u << ak)) continue;
                    Material::PassCache* a = lm_add_entries[ak];
                    if (!a || !a->programs.vs || !a->programs.ps) continue;
                    const uint32_t light_idx =
                        ol_ptr->add_light_index ? ol_ptr->add_light_index[li] : uint32_t(uintptr_t(ol_ptr->add[li]) >> 4);
                    enqueue_opaque_forward_add(geometry, dev, cur_cam, light_idx, ol_ptr->add[li], clipped, sc_rect, material,
                                               sd, add_pass, *a, lm_add_write_masks[ak], world, world_is_identity,
                                               tcache, world_idx, scratch, draw_geom, ranges, range_count,
                                               rigid_mesh, rigid_submesh);
                }
                continue;
            }
            Material::LitPasses& lp = lit_passes(material, sd, &sub, flm.pass_idx[pi]);
            for (uint32_t li = 0; li < ol_ptr->add_count; ++li) {
                const int ak = int(forward_kind(*ol_ptr, li, material));
                if (active_lm_occluded & uint16_t(1u << ak)) continue;
                if (!begin_forward_add_scissor(*ol_ptr, li, cur_cam)) continue;
                Material::PassCache* a = lit_entry(lp, material, sd, &sub, 2 + ak);
                if (!a || !a->programs.vs || !a->programs.ps) continue;
                g_lit_block = ol_ptr->add[li];
                const CamEnv* add_cam_ptr = nullptr;
                Material::PassDrawPlan& add_plan = ensure_and_update_pass_draw_plan(
                    material, sd, add_pass, *a, DrawPlanKind::Direct, world, world_is_identity, add_cam_ptr, &scratch,
                    &cur_cam);
                const bool add_reads_lm =
                    add_plan.reads_prop(ids.lm_color) || add_plan.reads_prop(ids.lm_st) ||
                    add_plan.reads_prop(ids.lm_hdr) || (dir_lm && add_plan.reads_prop(ids.lm_dir)) ||
                    (shadow_mask && add_plan.reads_prop(ids.lm_mask));
                if (!add_reads_lm) {
                    submit_pass_draw_plan_with_overrides(dev, material, sd, add_pass, *a, add_plan,
                                                         add_cam_ptr ? *add_cam_ptr : cur_cam, neg_det,
                                                         has_overrides ? override_props : nullptr, draw_geom, nullptr,
                                                         ranges, range_count);
                } else {
                    PropertySheet values;
                    if (has_overrides) values = *override_props;
                    std::vector<std::string> dummy_kw;
                    bind_lightmap(map, renderer, values, dummy_kw);
                    Props add_props{&values, &material->props, &sd, nullptr};
                    DrawEnv env = make_env(world);
                    if (ranges && range_count > 0) {
                        std::vector<std::string> add_kw = material->keywords;
                        append_add_keywords(add_kw, forward_kind(*ol_ptr, li, material));
                        PreparedPass pp;
                        if (prepare_pass(sd, add_pass, add_props, add_kw, env, pp)) {
                            submit_pass_ranges(pp, draw_geom, ranges, range_count);
                        }
                    } else {
                        draw_pass_resolved(dev, add_pass, *a->vs, *a->ps, a->programs, add_props, env, draw_geom);
                    }
                }
            }
            g_light_scissor_active = false;
            g_lit_block = nullptr;
        }
    }
    return true;
}

// Fast PassDrawPlan submission for single-pass and 2..4-pass ForwardBase / Unlit / Transparent
// meshes (both submit_mesh_draw and submit_mesh_draw_runs), including MaterialPropertyBlock
// overrides and baked lightmaps. Eliminates per-draw select_variant, pair_programs,
// bind_stage_direct, resolve_state, and PreparedPass heap allocations.
bool try_submit_mesh_pass_plan(Material* material, const ShaderData& sd, const SubShader& sub, const Matrix4& world,
                               const gfx::DrawCall& call, const std::vector<std::string>* extra_keywords,
                               const gfx::DrawIndexRange* ranges, size_t range_count,
                               detail::TransformWorldCache* tcache = nullptr,
                               uint32_t world_idx = detail::TransformWorldCache::kInvalid,
                               const PropertySheet* override_props = nullptr, const Renderer* renderer = nullptr,
                               const BakedLightmap* map = nullptr, Mesh* rigid_mesh = nullptr,
                               int rigid_submesh = -1) {
    gfx::Device* dev = device();
    if (!dev || !draw_plan_enabled()) return false;
    const bool has_overrides = (override_props && !override_props->all().empty());
    if (map && map->color) {
        if (extra_keywords && !extra_keywords->empty()) return false;
        return try_submit_forward_lightmap_pass_plan(material, sd, sub, world, call,
                                                     has_overrides ? override_props : nullptr, renderer, *map, ranges,
                                                     range_count, tcache, world_idx, rigid_mesh, rigid_submesh);
    }
    Material::PassCache* pc = resolve_material_pass_cache(material, sd, &sub, extra_keywords, true, false);
    const bool world_is_identity = (tcache != nullptr && world_idx != detail::TransformWorldCache::kInvalid)
                                       ? tcache->is_identity_at(world_idx)
                                       : world.is_identity();
    const CamEnv& cur_cam = current_cam_env();
    DrawMatrixScratch scratch;
    scratch.tcache = tcache;
    scratch.world_idx = world_idx;
    if (pc && pc->valid_single_pass) {
        flush_legacy_prepass_fast();
        if (pc->grab_pass_index >= 0) grab(sub.passes[size_t(pc->grab_pass_index)]);
        if (pc->lit_base) {
            const bool want_defer = opaque_forward_add_can_defer();
            if (!has_overrides && (!extra_keywords || extra_keywords->empty()) && pc->grab_pass_index < 0 &&
                (want_defer || detail::g_opaque_fwdadd_has_pending)) {
                const int base_index = pc->single_pass_index;
                const ShaderPass& base_pass = sub.passes[size_t(base_index)];
                if (!lighting_matters(pc->light_reads)) {
                    if (pc->programs.vs && pc->programs.ps) {
                        if (detail::g_opaque_fwdadd_has_pending) {
                            const bool can_keep =
                                material->queue() <= 2500 && !g_stencil_override &&
                                [&]() {
                                    const gfx::PipelineState& st = ensure_pass_draw_plan_state(
                                        material, sd, base_pass, *pc, DrawPlanKind::Direct);
                                    return is_safe_opaque_base_state(st, pc->programs.ps) &&
                                           (g_opaque_fwdadd_batch.pending_write_mask &
                                            ~gfx::draw_blend(pc->programs.ps, st.blend).write_mask) == 0;
                                }();
                            if (!can_keep) flush_opaque_forward_add_fast();
                        }
                        execute_pass_draw_plan_runs(dev, material, sd, base_pass, *pc, DrawPlanKind::Direct, nullptr,
                                                    world, call, world_is_identity, &scratch, ranges, range_count,
                                                    &cur_cam);
                    }
                    return true;
                }
                Material::LitPasses& lp = lit_passes(material, sd, &sub, base_index);
                const OnePassLightMode op_mode =
                    sprite_onepass_lights_enabled() ? resolve_lit_onepass(lp, material, sd, &sub)
                                                    : OnePassLightMode::Off;
                const ObjectLights& ol = object_lights(op_mode);
                const int base_slot = ol.vertex_lights ? 1 : 0;
                Material::PassCache* b = lit_entry(lp, material, sd, &sub, base_slot);
                if (b && b->programs.vs && b->programs.ps && material->queue() <= 2500 && !g_stencil_override) {
                    static_assert(int(AddKind::Count) <= 16, "AddKind bitmask width");
                    const uint64_t cur_mver = material->props.version();
                    const auto& cur_gp = global_properties();
                    const uint64_t cur_glver = cur_gp.layout_version();
                    const uint64_t cur_gpver = lp.opaque_state_has_global_dep ? cur_gp.version() : lp.opaque_state_gprops_ver;
                    if (lp.opaque_state_mat_ver != cur_mver || lp.opaque_state_glayout_ver != cur_glver ||
                        lp.opaque_state_gprops_ver != cur_gpver) {
                        lp.opaque_state_mat_ver = cur_mver;
                        lp.opaque_state_glayout_ver = cur_glver;
                        lp.opaque_state_gprops_ver = cur_gp.version();
                        lp.opaque_state_has_global_dep = false;
                        lp.opaque_base_checked = 0;
                        lp.opaque_add_checked[0] = lp.opaque_add_checked[1] = 0;
                        lp.opaque_add_occluded[0] = lp.opaque_add_occluded[1] = 0;
                    }
                    const uint8_t bbit = uint8_t(1u << base_slot);
                    const gfx::PipelineState* base_st_ptr = nullptr;
                    if (!(lp.opaque_base_checked & bbit)) {
                        const gfx::PipelineState& st =
                            ensure_pass_draw_plan_state(material, sd, base_pass, *b, DrawPlanKind::Direct);
                        base_st_ptr = &st;
                        if (b->plan_direct && !b->plan_direct->global_state_deps.empty()) {
                            lp.opaque_state_has_global_dep = true;
                        }
                        const bool safe = is_safe_opaque_base_state(st, b->programs.ps);
                        lp.opaque_base_checked |= bbit;
                        if (safe) lp.opaque_base_safe |= bbit;
                        else lp.opaque_base_safe &= ~bbit;
                        lp.opaque_base_wm[base_slot] = gfx::draw_blend(b->programs.ps, st.blend).write_mask;
                    }
                    const bool base_safe = (lp.opaque_base_safe & bbit) != 0;
                    const uint8_t base_wm = lp.opaque_base_wm[base_slot];
                    bool all_adds_safe = base_safe;
                    uint16_t draw_occluded_mask = 0u;
                    Material::PassCache* add_entries[int(AddKind::Count)] = {};
                    uint8_t add_write_masks[int(AddKind::Count)] = {};
                    uint8_t need_nt_mask = uint8_t((b->vs_channel_mask >> 1) & 3u);
                    uint8_t all_add_nt_mask = need_nt_mask;
                    if (ol.add_count && lp.add_index >= 0) {
                        const ShaderPass& add_pass = sub.passes[size_t(lp.add_index)];
                        uint16_t seen_kinds = 0u;
                        for (uint32_t i = 0; i < ol.add_count; ++i) {
                            const int ak = int(forward_kind(ol, i, material));
                            const uint16_t bit = uint16_t(1u << ak);
                            if (seen_kinds & bit) continue;
                            seen_kinds |= bit;
                            Material::PassCache* a = lit_entry(lp, material, sd, &sub, 2 + ak);
                            add_entries[ak] = a;
                            if (!a || !a->programs.vs || !a->programs.ps) continue;
                            all_add_nt_mask |= uint8_t((a->vs_channel_mask >> 1) & 3u);
                            bool kind_occluded = false;
                            if (base_safe) {
                                if (!(lp.opaque_add_checked[base_slot] & bit)) {
                                    if (!base_st_ptr) {
                                        base_st_ptr = &ensure_pass_draw_plan_state(material, sd, base_pass, *b,
                                                                                   DrawPlanKind::Direct);
                                    }
                                    const gfx::PipelineState& add_st =
                                        ensure_pass_draw_plan_state(material, sd, add_pass, *a, DrawPlanKind::Direct);
                                    if (a->plan_direct && !a->plan_direct->global_state_deps.empty()) {
                                        lp.opaque_state_has_global_dep = true;
                                    }
                                    const bool occluded = is_strictly_occluded_opaque_add_state(
                                        add_st, a->programs.ps, *base_st_ptr, b->programs.ps);
                                    const bool asafe =
                                        is_safe_opaque_add_state(add_st, a->programs.ps, *base_st_ptr, b->programs.ps);
                                    lp.opaque_add_checked[base_slot] |= bit;
                                    if (occluded) lp.opaque_add_occluded[base_slot] |= bit;
                                    else lp.opaque_add_occluded[base_slot] &= ~bit;
                                    if (asafe) {
                                        lp.opaque_add_safe[base_slot] |= bit;
                                        lp.opaque_add_wm[base_slot][ak] =
                                            gfx::draw_blend(a->programs.ps, add_st.blend).write_mask;
                                    } else {
                                        lp.opaque_add_safe[base_slot] &= ~bit;
                                        lp.opaque_add_wm[base_slot][ak] = 0;
                                    }
                                }
                                if (want_defer && (lp.opaque_add_occluded[base_slot] & bit) &&
                                    same_opaque_add_position_path(call, b->programs.vs, a->programs.vs)) {
                                    kind_occluded = true;
                                    draw_occluded_mask |= bit;
                                }
                                if (all_adds_safe) {
                                    if (kind_occluded) {
                                        add_write_masks[ak] = 0;
                                    } else if (!(lp.opaque_add_safe[base_slot] & bit)) {
                                        all_adds_safe = false;
                                    } else {
                                        add_write_masks[ak] = lp.opaque_add_wm[base_slot][ak];
                                    }
                                }
                            }
                            if (!kind_occluded) {
                                need_nt_mask |= uint8_t((a->vs_channel_mask >> 1) & 3u);
                            }
                        }
                    }
                    if (!base_safe || !all_adds_safe ||
                        (detail::g_opaque_fwdadd_has_pending &&
                         (g_opaque_fwdadd_batch.pending_write_mask & ~base_wm) != 0)) {
                        flush_opaque_forward_add_fast();
                    }
                    std::optional<NormalFallback> fallback;
                    const gfx::DrawCall& c = with_default_normals(call, fallback, need_nt_mask);
                    g_lit_block = ol.base;
                    g_light_scissor_active = false;
                    const bool base_submitted = execute_pass_draw_plan_runs(
                        dev, material, sd, base_pass, *b, DrawPlanKind::Direct, nullptr, world, c,
                        world_is_identity, &scratch, ranges, range_count, &cur_cam);
                    if (ol.add_count && lp.add_index >= 0) {
                        const ShaderPass& add_pass = sub.passes[size_t(lp.add_index)];
                        const uint16_t active_occluded_mask = base_submitted ? draw_occluded_mask : 0u;
                        const bool can_defer_adds = want_defer && all_adds_safe && base_submitted;
                        if (!can_defer_adds && want_defer && all_adds_safe) flush_opaque_forward_add_fast();
                        std::optional<NormalFallback> add_fallback;
                        const gfx::DrawCall& add_c =
                            (!base_submitted && draw_occluded_mask != 0u)
                                ? with_default_normals(call, add_fallback, all_add_nt_mask)
                                : c;
                        if (can_defer_adds) {
                            uint32_t geometry = UINT32_MAX;
                            for (uint32_t i = 0; i < ol.add_count; ++i) {
                                bool clipped = false;
                                gfx::Viewport sc_rect{};
                                if (!compute_forward_add_scissor(ol, i, cur_cam, clipped, sc_rect)) continue;
                                const int ak = int(forward_kind(ol, i, material));
                                if (active_occluded_mask & uint16_t(1u << ak)) continue;
                                Material::PassCache* a = add_entries[ak];
                                if (!a || !a->programs.vs || !a->programs.ps) continue;
                                const uint32_t light_idx =
                                    ol.add_light_index ? ol.add_light_index[i] : uint32_t(uintptr_t(ol.add[i]) >> 4);
                                enqueue_opaque_forward_add(geometry, dev, cur_cam, light_idx, ol.add[i], clipped, sc_rect,
                                                           material, sd, add_pass, *a, add_write_masks[ak], world,
                                                           world_is_identity, tcache, world_idx, scratch, add_c, ranges,
                                                           range_count, rigid_mesh, rigid_submesh);
                            }
                        } else {
                            for (uint32_t i = 0; i < ol.add_count; ++i) {
                                const int ak = int(forward_kind(ol, i, material));
                                if (active_occluded_mask & uint16_t(1u << ak)) continue;
                                if (!begin_forward_add_scissor(ol, i, cur_cam)) continue;
                                Material::PassCache* a = add_entries[ak];
                                if (!a || !a->programs.vs || !a->programs.ps) continue;
                                g_lit_block = ol.add[i];
                                execute_pass_draw_plan_runs(dev, material, sd, add_pass, *a, DrawPlanKind::Direct,
                                                            nullptr, world, add_c, world_is_identity, &scratch, ranges,
                                                            range_count, &cur_cam);
                            }
                        }
                    }
                    g_light_scissor_active = false;
                    g_lit_block = nullptr;
                    return true;
                }
                flush_opaque_forward_add_fast();
            } else if (detail::g_opaque_fwdadd_has_pending) {
                flush_opaque_forward_add_fast();
            }
            draw_lit(material, sd, &sub, *pc, call,
                     [&](const ShaderPass& pass, Material::PassCache& lpc, const gfx::DrawCall& c) {
                         if (!lpc.programs.vs || !lpc.programs.ps) return;
                         if (has_overrides) {
                             execute_pass_draw_plan_runs_with_overrides(dev, material, sd, pass, lpc, override_props,
                                                                        world, c, world_is_identity, &scratch, ranges,
                                                                        range_count, &cur_cam);
                         } else {
                             execute_pass_draw_plan_runs(dev, material, sd, pass, lpc, DrawPlanKind::Direct, nullptr,
                                                         world, c, world_is_identity, &scratch, ranges, range_count,
                                                         &cur_cam);
                         }
                     });
            return true;
        }
        if (pc->programs.vs && pc->programs.ps) {
            const ShaderPass& pass = sub.passes[size_t(pc->single_pass_index)];
            if (detail::g_opaque_fwdadd_has_pending) {
                const bool can_keep =
                    !has_overrides && (!extra_keywords || extra_keywords->empty()) && pc->grab_pass_index < 0 &&
                    material->queue() <= 2500 && !g_stencil_override &&
                    [&]() {
                        const gfx::PipelineState& st =
                            ensure_pass_draw_plan_state(material, sd, pass, *pc, DrawPlanKind::Direct);
                        return is_safe_opaque_base_state(st, pc->programs.ps) &&
                               (g_opaque_fwdadd_batch.pending_write_mask &
                                ~gfx::draw_blend(pc->programs.ps, st.blend).write_mask) == 0;
                    }();
                if (!can_keep) flush_opaque_forward_add_fast();
            }
            if (has_overrides) {
                execute_pass_draw_plan_runs_with_overrides(dev, material, sd, pass, *pc, override_props, world, call,
                                                           world_is_identity, &scratch, ranges, range_count, &cur_cam);
            } else {
                execute_pass_draw_plan_runs(dev, material, sd, pass, *pc, DrawPlanKind::Direct, nullptr, world, call,
                                            world_is_identity, &scratch, ranges, range_count, &cur_cam);
            }
        }
        return true;
    }
    if (extra_keywords && !extra_keywords->empty()) return false;

    // Multi-pass Forward cache (2..4 normal camera passes, no GrabPass when device grabs).
    if (!material->pass_cache_) material->pass_cache_ = std::make_unique<Material::PassCaches>();
    auto& mp_ptr = material->pass_cache_->multi_pass;
    if (!mp_ptr) mp_ptr.reset(new Material::MultiPassCache());
    Material::MultiPassCache& mp = *mp_ptr;
    const uint64_t ggen = global_keywords_generation();
    const uint32_t mp_pcount = uint32_t(sub.passes.size());
    if (mp.dev != dev || mp.shader_id != material->shader->instance_id || mp.sd != &sd || mp.sub != &sub ||
        mp.global_kw_gen != ggen || mp.mat_kw_ver != material->keywords_version ||
        mp.mat_kw_count != material->keywords.size() || mp.pass_count != mp_pcount) {
        mp = Material::MultiPassCache{};
        mp.dev = dev;
        mp.shader_id = material->shader->instance_id;
        mp.sd = &sd;
        mp.sub = &sub;
        mp.global_kw_gen = ggen;
        mp.mat_kw_ver = material->keywords_version;
        mp.mat_kw_count = material->keywords.size();
        mp.pass_count = mp_pcount;
        const bool dev_grabs = dev->grabs();
        bool ok = true;
        int n_drawn = 0;
        for (size_t i = 0; i < sub.passes.size(); ++i) {
            const ShaderPass& pass = sub.passes[i];
            if (!pass_drawn_by_camera(pass)) continue;
            if (pass.type == 2) {
                if (!dev_grabs) continue;
                ok = false;
                break;
            }
            if (pass.type != 0 || n_drawn >= Material::MultiPassCache::kMaxPasses) {
                ok = false;
                break;
            }
            mp.pass_idx[n_drawn++] = int16_t(i);
        }
        if (ok && n_drawn >= 2) {
            const std::vector<std::string>* kws = merge_keywords(material->keywords, nullptr);
            for (int pi = 0; pi < n_drawn; ++pi) {
                const ShaderPass& pass = sub.passes[size_t(mp.pass_idx[pi])];
                Material::PassCache& epc = mp.passes[pi];
                epc.single_pass_index = mp.pass_idx[pi];
                const ProgramVariant* vs = select_variant(sd, pass.vs, *kws);
                const ProgramVariant* ps = select_variant(sd, pass.ps, *kws);
                if (vs && ps) {
                    epc.vs = vs;
                    epc.ps = ps;
                    epc.programs = pair_programs(*vs, *ps);
                    if (light_mode_of(pass) == LightMode::ForwardBase) {
                        const uint8_t r = classify_lit_pass(sd, sub, pass, *kws);
                        epc.light_reads = uint8_t(r & ~kHasAddPass);
                        epc.lit_base = (r != 0);
                    }
                }
            }
            mp.count = uint8_t(n_drawn);
            mp.valid = true;
        }
    }
    if (!mp.valid) return false;
    flush_opaque_forward_add_fast();
    flush_legacy_prepass_fast();
    for (uint8_t pi = 0; pi < mp.count; ++pi) {
        Material::PassCache& epc = mp.passes[pi];
        const ShaderPass& pass = sub.passes[size_t(mp.pass_idx[pi])];
        if (!epc.vs || !epc.ps) continue;
        if (epc.lit_base) {
            draw_lit(material, sd, &sub, epc, call,
                     [&](const ShaderPass& lpass, Material::PassCache& lpc, const gfx::DrawCall& c) {
                         if (!lpc.programs.vs || !lpc.programs.ps) return;
                         if (has_overrides) {
                             execute_pass_draw_plan_runs_with_overrides(dev, material, sd, lpass, lpc, override_props,
                                                                        world, c, world_is_identity, &scratch, ranges,
                                                                        range_count, &cur_cam);
                         } else {
                             execute_pass_draw_plan_runs(dev, material, sd, lpass, lpc, DrawPlanKind::Direct, nullptr,
                                                         world, c, world_is_identity, &scratch, ranges, range_count,
                                                         &cur_cam);
                         }
                     });
        } else if (epc.programs.vs && epc.programs.ps) {
            if (has_overrides) {
                execute_pass_draw_plan_runs_with_overrides(dev, material, sd, pass, epc, override_props, world, call,
                                                           world_is_identity, &scratch, ranges, range_count, &cur_cam);
            } else {
                execute_pass_draw_plan_runs(dev, material, sd, pass, epc, DrawPlanKind::Direct, nullptr, world, call,
                                            world_is_identity, &scratch, ranges, range_count, &cur_cam);
            }
        }
    }
    return true;
}

}  // namespace

bool detail::submit_skybox_draw(Material* mat, const CamEnv& sky, const gfx::DrawCall& call) {
    flush_opaque_forward_add_fast();
    gfx::Device* dev = device();
    if (!dev || !draw_plan_enabled() || !mat || mat->is_destroyed() || !mat->shader || mat->shader->is_destroyed() ||
        !mat->shader->data)
        return false;
    const ShaderData& sd = *mat->shader->data;
    const SubShader* sub = sd.active();
    if (!sub || sub->passes.size() != 1 || light_mode_of(sub->passes.front()) != LightMode::Unlit) return false;
    Material::PassCache* pc = resolve_material_pass_cache(mat, sd, sub, nullptr, false, false);
    if (!pc || !pc->valid_single_pass || !pc->vs || !pc->ps || !pc->programs.vs || !pc->programs.ps) return false;
    // The PC texture backend only has 2D views. A cubemap sampler cannot use its default 2D texture.
    for (const ProgramVariant* stage : {pc->vs, pc->ps})
        for (const TexBinding& t : stage->textures)
            if (t.dim != 2) return true;  // handled (skip drawing, matching draw_skybox)
    const CamEnv* cam_ptr = nullptr;
    Material::PassDrawPlan& plan = ensure_and_update_pass_draw_plan(
        mat, sd, sub->passes.front(), *pc, DrawPlanKind::Direct, Matrix4::identity(), true, cam_ptr, nullptr, &sky);
    gfx::PipelineState st = plan.base_state;
    st.zwrite = false;
    submit_pass_draw_plan_body(dev, mat, sd, *pc, plan, sky, false, nullptr, call, &st);
    return true;
}

bool detail::material_is_opaque_coalesceable(Material* material) {
    if (!material || material->is_destroyed() || !material->shader || material->shader->is_destroyed() ||
        !material->shader->data)
        return false;
    const int q = material->queue();
    if (q > 2500) return false;
    const ShaderData& sd = *material->shader->data;
    const SubShader* sub = sd.active();
    if (!sub) return false;
    const bool is_deferred = g_current && g_current->rendering_path == Camera::DeferredLighting && !g_current->orthographic;
    const uint64_t pver = material->props.value_version();
    const uint64_t gver = global_properties().value_version();
    if (!material->pass_cache_) material->pass_cache_ = std::make_unique<Material::PassCaches>();
    auto& pc = *material->pass_cache_;
    if (pc.opaque_coalesce_shader_id == material->shader->instance_id && pc.opaque_coalesce_sd == &sd &&
        pc.opaque_coalesce_sub == sub &&
        (!pc.opaque_coalesce_state_dynamic ||
         (pc.opaque_coalesce_props_ver == pver && pc.opaque_coalesce_global_ver == gver)) &&
        pc.opaque_coalesce_queue == q && pc.opaque_coalesce_deferred == is_deferred) {
        return pc.opaque_coalesce_ok;
    }
    pc.opaque_coalesce_shader_id = material->shader->instance_id;
    pc.opaque_coalesce_sd = &sd;
    pc.opaque_coalesce_sub = sub;
    pc.opaque_coalesce_props_ver = pver;
    pc.opaque_coalesce_global_ver = gver;
    pc.opaque_coalesce_queue = q;
    pc.opaque_coalesce_deferred = is_deferred;
    pc.opaque_coalesce_state_dynamic = true;
    pc.opaque_coalesce_ok = false;

    const Props state_props{nullptr, &material->props, &sd, nullptr};
    const ShaderPass *base = nullptr, *final = nullptr;
    if (is_deferred && legacy_passes(*sub, base, final)) {
        pc.opaque_coalesce_state_dynamic =
            pass_state_reads_any_shader_prop(base->state) || pass_state_reads_any_shader_prop(final->state);
        const gfx::PipelineState bs = resolve_state(base->state, state_props, false);
        const gfx::PipelineState fs = resolve_state(final->state, state_props, false);
        const bool ok = bs.zwrite && !bs.stencil.enabled && !fs.stencil.enabled && !fs.blend.enabled() &&
                        (bs.ztest == 3 || bs.ztest == 4 || bs.ztest == 5 || bs.ztest == 7);
        pc.opaque_coalesce_ok = ok;
        return ok;
    }
    // Forward opaque: require at least one drawable pass, no GrabPass, no stencil, ZWrite on, no blending.
    bool any = false;
    bool state_dynamic = false;
    for (const ShaderPass& p : sub->passes) {
        if (p.type == 2) {
            pc.opaque_coalesce_state_dynamic = false;
            return false;  // GrabPass
        }
        if (!pass_drawn_by_camera(p)) continue;
        if (pass_state_reads_any_shader_prop(p.state)) state_dynamic = true;
        const gfx::PipelineState st = resolve_state(p.state, state_props, false);
        if (st.stencil.enabled || !st.zwrite || st.blend.enabled()) {
            pc.opaque_coalesce_state_dynamic = state_dynamic;
            return false;
        }
        any = true;
    }
    pc.opaque_coalesce_state_dynamic = state_dynamic;
    pc.opaque_coalesce_ok = any;
    return any;
}

namespace {

bool is_object_transform(int32_t prop) {
    const uint8_t k = builtins().kind_of(prop);
    return k == Builtins::ObjectToWorld || k == Builtins::WorldToObject || k == Builtins::MatrixMVP ||
           k == Builtins::MatrixMV || k == Builtins::WorldTransformParams;
}

bool ps_reads_object_transform(const ProgramVariant& ps, const gfx::Program& program) {
    // A replacement fragment program can both drop and introduce transform reads.
    // Check the resolved pair, including qualified buffer members and matrix arrays.
    const auto reflected = program.reads_any_uniform([](std::string_view name) {
        const auto dot = name.rfind('.');
        if (dot != name.npos) name.remove_prefix(dot + 1);
        return is_object_transform(property_id(name.substr(0, name.find('['))));
    });
    if (reflected.has_value()) return *reflected;
    for (const CBLayout& cb : ps.cbs)
        for (const CBParam& cp : cb.params)
            if (is_object_transform(cp.prop)) return true;
    return false;
}

}  // namespace

uint8_t detail::material_dynamic_batch_3d_flags(Material* material) { return material_dynamic_batch_3d_flags(material, nullptr); }

uint8_t detail::material_dynamic_batch_3d_flags(Material* material, OnePassLightMode* out_onepass) {
    if (out_onepass) *out_onepass = OnePassLightMode::Off;
    if (!material || material->is_destroyed() || !material->shader || material->shader->is_destroyed() ||
        !material->shader->data)
        return 0;
    const ShaderData& sd = *material->shader->data;
    const SubShader* sub = sd.active();
    if (!sub) return 0;
    const int q = material->queue();
    const bool is_deferred =
        g_current && g_current->rendering_path == Camera::DeferredLighting && !g_current->orthographic && q <= 2500;
    const gfx::Device* dev = device();
    const uint64_t ggen = global_keywords_generation();
    const uint64_t kw_ver = material->keywords_version;
    const size_t kw_count = material->keywords.size();
    if (!material->pass_cache_) material->pass_cache_ = std::make_unique<Material::PassCaches>();
    auto& pc = *material->pass_cache_;
    const bool hdr = is_deferred && camera_effect_format(g_current) != fmt::R8G8B8A8_UNorm;
    const bool op_on = sprite_onepass_lights_enabled();
    if (pc.dyn_batch3d_shader_id == material->shader->instance_id && pc.dyn_batch3d_sd == &sd &&
        pc.dyn_batch3d_sub == sub && pc.dyn_batch3d_dev == dev && pc.dyn_batch3d_kw_ver == kw_ver &&
        pc.dyn_batch3d_global_kw_gen == ggen && pc.dyn_batch3d_kw_count == kw_count && pc.dyn_batch3d_queue == q &&
        pc.dyn_batch3d_deferred == is_deferred && pc.dyn_batch3d_hdr == hdr && pc.dyn_batch3d_onepass_on == op_on) {
        if (out_onepass) *out_onepass = static_cast<OnePassLightMode>(pc.dyn_batch3d_onepass);
        return pc.dyn_batch3d_flags;
    }
    pc.dyn_batch3d_shader_id = material->shader->instance_id;
    pc.dyn_batch3d_sd = &sd;
    pc.dyn_batch3d_sub = sub;
    pc.dyn_batch3d_dev = dev;
    pc.dyn_batch3d_kw_ver = kw_ver;
    pc.dyn_batch3d_global_kw_gen = ggen;
    pc.dyn_batch3d_kw_count = kw_count;
    pc.dyn_batch3d_queue = q;
    pc.dyn_batch3d_deferred = is_deferred;
    pc.dyn_batch3d_hdr = hdr;
    pc.dyn_batch3d_onepass_on = op_on;
    pc.dyn_batch3d_flags = 0;
    pc.dyn_batch3d_onepass = 0;

    if (subshader_disables_batching(*sub)) return 0;

    uint8_t instance_flags = kInstanceRows | kInstanceColor;
    for (const auto& pass : sub->passes)
        if (pass.type == 2) instance_flags = 0;  // Also guard legacy prepass shaders with a GrabPass.
    auto check_pass_kw = [&](const ShaderPass& p, const std::vector<std::string>& kws, bool& out_drew,
                             bool& out_reads_light, uint8_t& out_inst, bool spot_cookie = false) -> bool {
        const ProgramVariant *vs = nullptr, *ps = nullptr;
        // pair_programs materializes both stages synchronously before we cache the flags.
        PairPrograms pp;
        if (!drawable(p, sd, kws, vs, ps, &pp, spot_cookie)) {
            out_drew = false;
            return true;
        }
        out_drew = true;
        if (!programs_allow_batching(pp.vs, pp.ps)) return false;
        out_inst &= instance_inputs(*pp.vs);
        if (vs_reads_flip(vs)) return false;
        if (ps_reads_object_transform(*ps, *pp.ps)) return false;
        if (light_reads_of(vs, ps) != 0) out_reads_light = true;
        return true;
    };

    const ShaderPass *base = nullptr, *final = nullptr;
    if (is_deferred && legacy_passes(*sub, base, final)) {
        bool d0 = false, d1 = false, rl = false;
        std::vector<std::string> final_kw = material->keywords;
        final_kw.emplace_back("LIGHTPROBE_SH");
        if (hdr) final_kw.emplace_back("UNITY_HDR_ON");
        if (!check_pass_kw(*base, material->keywords, d0, rl, instance_flags) ||
            !check_pass_kw(*final, final_kw, d1, rl, instance_flags) || !d0 || !d1)
            return 0;
        pc.dyn_batch3d_flags = kDynBatch3dAllowed | kDynBatch3dLegacy | instance_flags;
        return pc.dyn_batch3d_flags;
    }

    int drawable_passes = 0;
    bool has_fwd_base = false;
    bool has_fwd_add = false;
    bool fwd_add_local_ok = true;
    bool fwd_add_inst_ok = true;
    bool reads_light = false;
    std::vector<std::string> lit_kw;
    for (const ShaderPass& p : sub->passes) {
        if (p.type == 2) return 0;  // GrabPass
        const LightMode lm = light_mode_of(p);
        if (lm == LightMode::ForwardAdd) {
            bool drew = false, rl = false;
            if (!check_pass_kw(p, material->keywords, drew, rl, instance_flags)) return 0;
            if (drew) has_fwd_add = true;
            // Directional adds can run without local lights.
            for (AddKind kind : {AddKind::Directional, AddKind::DirectionalCookie}) {
                lit_kw = material->keywords;
                append_add_keywords(lit_kw, kind);
                if (!check_pass_kw(p, lit_kw, drew, rl, instance_flags)) return 0;
                if (drew) has_fwd_add = true;
            }
            // Check local ForwardAdd variants separately so a failing local add variant only blocks
            // local-light batching/instancing (and mesh particle color instancing), not 0-local-light draws.
            static constexpr AddKind kLocalAddKinds[] = {
                AddKind::Point, AddKind::Spot, AddKind::SpotCookie,
            };
            for (AddKind kind : kLocalAddKinds) {
                lit_kw = material->keywords;
                append_add_keywords(lit_kw, kind);
                uint8_t local_inst = kInstanceRows | kInstanceColor;
                bool ldrew = false, lrl = false;
                if (!check_pass_kw(p, lit_kw, ldrew, lrl, local_inst, kind == AddKind::SpotCookie)) {
                    fwd_add_local_ok = false;
                    fwd_add_inst_ok = false;
                    instance_flags &= ~kInstanceColor;
                } else if (ldrew) {
                    has_fwd_add = true;
                    if (!(local_inst & kInstanceRows)) fwd_add_inst_ok = false;
                    if (!(local_inst & kInstanceColor)) instance_flags &= ~kInstanceColor;
                }
            }
            continue;
        }
        if (!pass_drawn_by_camera(p)) continue;
        bool drew = false, rl = false;
        if (!check_pass_kw(p, material->keywords, drew, rl, instance_flags)) return 0;
        if (lm == LightMode::ForwardBase) {
            bool lit_drew = drew;
            for (bool vl : {false, true}) {
                lit_kw.assign(material->keywords.begin(), material->keywords.end());
                add_base_keywords(lit_kw, vl);
                bool d = false;
                if (!check_pass_kw(p, lit_kw, d, rl, instance_flags)) return 0;
                lit_drew = lit_drew || d;
            }
            if (!lit_drew) continue;
            ++drawable_passes;
            has_fwd_base = true;
            if (rl) reads_light = true;
        } else {
            if (!drew) continue;
            ++drawable_passes;
        }
    }
    // Only single-pass Forward (with optional ForwardAdd, handled above) is safe to batch across
    // objects; multi-pass Forward shaders (e.g. outline or 2-pass transparent) depend on per-object
    // pass interleaving.
    if (drawable_passes != 1) return 0;
    uint8_t flags = kDynBatch3dAllowed | instance_flags;
    if (has_fwd_base && (reads_light || has_fwd_add)) {
        flags |= kDynBatch3dForwardLit;
        if (!has_fwd_add || fwd_add_local_ok) flags |= kDynBatch3dForwardAddAllowed;
        if ((instance_flags & kInstanceRows) && (!has_fwd_add || fwd_add_inst_ok)) flags |= kInstanceForwardAddRows;
        if (op_on) {
            if (Material::PassCache* spc = resolve_material_pass_cache(material, sd, sub, nullptr, true, false);
                spc && spc->valid_single_pass && spc->lit_base) {
                Material::LitPasses& lp = lit_passes(material, sd, sub, spc->single_pass_index);
                pc.dyn_batch3d_onepass = uint8_t(resolve_lit_onepass(lp, material, sd, sub));
            }
        }
    }
    pc.dyn_batch3d_flags = flags;
    if (out_onepass) *out_onepass = static_cast<OnePassLightMode>(pc.dyn_batch3d_onepass);
    return flags;
}

void detail::submit_mesh_draw_call(const gfx::DrawCall& call, const Matrix4& world, Material* material) {
    if (!device() || !material || material->is_destroyed() || !material->shader || material->shader->is_destroyed() ||
        !material->shader->data)
        return;
    const ShaderData& sd = *material->shader->data;
    const SubShader* sub = sd.active();
    if (!sub) return;

    const LightTarget* target = light_target();
    if (target && target->casting) {
        flush_opaque_forward_add_fast();
        if (material->queue() <= 2500) {
            const std::vector<std::string>* kws = merge_keywords(material->keywords, nullptr);
            Props props{nullptr, &material->props, &sd, nullptr};
            submit_shadow_caster(world, call, target->casting, shadow_cutout(*sub, props, *kws));
        }
        return;
    }
    const Renderer* renderer = target ? target->renderer : nullptr;
    bool try_legacy_slow = (g_current && g_current->rendering_path == Camera::DeferredLighting &&
                            !g_current->orthographic && material->queue() <= 2500);
    if (try_legacy_slow && draw_plan_enabled()) {
        const LegacyCachedResult r = draw_legacy_prepass_cached(material, sd, *sub, world, call, renderer, nullptr, 0,
                                                                nullptr, nullptr, TransformWorldCache::kInvalid);
        if (r == LegacyCachedResult::Handled) return;
        if (r == LegacyCachedResult::NotLegacy) try_legacy_slow = false;
    }
    if (!try_legacy_slow) {
        if (try_submit_mesh_pass_plan(material, sd, *sub, world, call, nullptr, nullptr, 0, nullptr,
                                      TransformWorldCache::kInvalid, nullptr, renderer, nullptr))
            return;
    }
    const std::vector<std::string>* kws = merge_keywords(material->keywords, nullptr);
    Props props{nullptr, &material->props, &sd, nullptr};
    DrawEnv env = make_env(world);
    if (try_legacy_slow && draw_legacy_prepass(sd, *sub, props, *kws, env, call, nullptr)) return;
    flush_opaque_forward_add_fast();
    flush_legacy_prepass_fast();
    for (const ShaderPass& pass : sub->passes) {
        if (!pass_drawn_by_camera(pass)) continue;
        if (light_mode_of(pass) == LightMode::ForwardBase) {
            draw_pass_lit(material, sd, *sub, pass, props, *kws, env, call, nullptr);
            continue;
        }
        draw_pass(sd, pass, props, *kws, env, call);
    }
}

void detail::submit_mesh_draw_runs(Mesh* mesh, const gfx::DrawCall& base_call, const gfx::DrawIndexRange* ranges,
                                   size_t range_count, const Matrix4& world, Material* material,
                                   TransformWorldCache* tcache, uint32_t world_idx) {
    if (!device() || !mesh || mesh->is_destroyed() || !material || material->is_destroyed() || !material->shader ||
        material->shader->is_destroyed() || !material->shader->data || !ranges || !range_count)
        return;
    const ShaderData& sd = *material->shader->data;
    const SubShader* sub = sd.active();
    if (!sub) return;
    if (base_call.topology == gfx::Topology::Triangles && mesh->positions_collapsed() &&
        !material_may_displace_ui_vertices(material, nullptr))
        return;

    const LightTarget* target = light_target();
    if (target && target->casting) {
        flush_opaque_forward_add_fast();
        if (material->queue() <= 2500) {
            const std::vector<std::string>* kws = merge_keywords(material->keywords, nullptr);
            Props props{nullptr, &material->props, &sd, nullptr};
            const ShadowCutout cut = shadow_cutout(*sub, props, *kws);
            gfx::DrawCall c = base_call;
            for (size_t i = 0; i < range_count; ++i) {
                if (!ranges[i].index_count) continue;
                c.first_index = ranges[i].first_index;
                c.index_count = ranges[i].index_count;
                submit_shadow_caster(world, c, target->casting, cut);
            }
        }
        return;
    }
    const Renderer* renderer = target ? target->renderer : nullptr;
    bool try_legacy_slow = (g_current && g_current->rendering_path == Camera::DeferredLighting &&
                            !g_current->orthographic && material->queue() <= 2500);
    if (try_legacy_slow && draw_plan_enabled()) {
        const LegacyCachedResult r = draw_legacy_prepass_cached(material, sd, *sub, world, base_call, renderer, ranges,
                                                                range_count, nullptr, tcache, world_idx);
        if (r == LegacyCachedResult::Handled) return;
        if (r == LegacyCachedResult::NotLegacy) try_legacy_slow = false;
    }
    const BakedLightmap map = lightmaps().empty() ? BakedLightmap{} : baked_lightmap(renderer);
    if (!try_legacy_slow) {
        if (try_submit_mesh_pass_plan(material, sd, *sub, world, base_call, nullptr, ranges, range_count, tcache,
                                      world_idx, nullptr, renderer, map.color ? &map : nullptr))
            return;
    }
    const std::vector<std::string>* kws = merge_keywords(material->keywords, nullptr);
    Props props{nullptr, &material->props, &sd, nullptr};
    DrawEnv env = make_env(world);
    const std::vector<std::string>* baked_keywords = nullptr;
    PropertySheet values;
    std::vector<std::string> baked;
    if (map.color) {
        baked = *kws;
        bind_lightmap(map, renderer, values, baked);
        props.mpb = &values;
        baked_keywords = &baked;
    }
    if (try_legacy_slow) {
        gfx::DrawCall c = base_call;
        bool handled = true;
        for (size_t i = 0; i < range_count; ++i) {
            if (!ranges[i].index_count) continue;
            c.first_index = ranges[i].first_index;
            c.index_count = ranges[i].index_count;
            if (!draw_legacy_prepass(sd, *sub, props, *kws, env, c, baked_keywords)) {
                handled = false;
                break;
            }
        }
        if (handled) return;
    }
    flush_opaque_forward_add_fast();
    flush_legacy_prepass_fast();
    for (const ShaderPass& pass : sub->passes) {
        if (!pass_drawn_by_camera(pass)) continue;
        if (light_mode_of(pass) == LightMode::ForwardBase) {
            draw_pass_lit(material, sd, *sub, pass, props, *kws, env, base_call, baked_keywords, ranges, range_count);
            continue;
        }
        PreparedPass pp;
        if (prepare_pass(sd, pass, props, baked_keywords ? *baked_keywords : *kws, env, pp)) {
            submit_pass_ranges(pp, base_call, ranges, range_count);
        }
    }
}

// Conservative pre-skin lookahead. The actual selected VS is checked again
// at submission (including lit variants and separately queued final passes).
bool detail::material_may_skin(const Material* mat, size_t bones) {
    if (!mat || mat->is_destroyed() || !mat->shader || mat->shader->is_destroyed() || !mat->shader->data)
        return false;
    const auto& sd = *mat->shader->data;
    const auto* sub = sd.active();
    if (!sub) return false;
    auto matches = [&](const ShaderPass& pass, const std::vector<std::string>& kw) {
        // Slot zero resolves the material's own keywords without any extra pass keywords.
        // Reuse that exact pair only. Recheck the palette capacity for each mesh.
        if (&kw == &mat->keywords && mat->pass_cache_) {
            const auto& pc = mat->pass_cache_->slots[0];
            if (pc.valid_single_pass && pc.single_pass_index == &pass - sub->passes.data() &&
                pass_cache_matches(pc, mat, sd, sub, device(), global_keywords_generation()) && pc.programs.vs)
                return supports_gpu_skin(pc.programs.vs, bones, true);
        }
        const auto* vs = select_variant(sd, pass.vs, kw);
        const auto* ps = select_variant(sd, pass.ps, kw);
        return vs && ps && supports_gpu_skin(pair_programs(*vs, *ps).vs, bones, true);
    };
    for (const auto& pass : sub->passes) {
        const auto mode = light_mode_of(pass);
        if (pass.type || mode == LightMode::NotDrawn) continue;
        if (matches(pass, mat->keywords)) return true;
        if (mode == LightMode::PrePassFinal || mode == LightMode::ForwardBase) {
            auto kw = mat->keywords;
            if (mode == LightMode::PrePassFinal) {
                kw.emplace_back("LIGHTPROBE_SH");
                if (current_cam_env().want_hdr) kw.emplace_back("UNITY_HDR_ON");
            } else {
                add_base_keywords(kw, false);
            }
            if (matches(pass, kw)) return true;
        }
    }
    return false;
}

void detail::submit_mesh_draw_cached(MeshCall& mc, Mesh* mesh, int submesh, const Matrix4& world, Material* material,
                                     const PropertySheet* override_props,
                                     const std::vector<std::string>* extra_keywords, const gfx::VertexStream* skinned,
                                     TransformWorldCache* tcache, uint32_t world_idx, gfx::VertexSource* source) {
    if (!device() || !mesh || mesh->is_destroyed() || !material || material->is_destroyed() || !material->shader ||
        material->shader->is_destroyed() || !material->shader->data)
        return;
    const ShaderData& sd = *material->shader->data;
    const SubShader* sub = sd.active();
    if (!sub) return;
    // A triangle or quad submesh whose vertices all sit at one point covers no pixel, unless the vertex shader moves
    // them apart: nothing to draw, and no texture of the material needs to be on the device for it.
    if (!skinned && !source && mesh->positions_collapsed()) {
        const int topo = mesh->topology(submesh);
        if ((topo == 0 || topo == 2) && !material_may_displace_ui_vertices(material, extra_keywords)) return;
    }
    if (!mesh->geometry(submesh, mc.call, mc.attribs, skinned, source != nullptr)) return;
    // geometry() replaces every active attribute, stream and index field.
    // A previous shadow pass may also have resolved a vertex source in place.
    mc.call.uniform_buffers = nullptr;
    mc.call.vertex_source = source;

    const LightTarget* target = light_target();
    if (target && target->casting) {
        flush_opaque_forward_add_fast();
        if (material->queue() <= 2500) {
            const std::vector<std::string>* kws = merge_keywords(material->keywords, extra_keywords);
            Props props{override_props, &material->props, &sd, nullptr};
            if (!mc.call.resolve_vertices(nullptr)) return;
            submit_shadow_caster(world, mc.call, target->casting, shadow_cutout(*sub, props, *kws));
        }
        return;
    }
    const Renderer* renderer = target ? target->renderer : nullptr;
    const bool has_overrides = (override_props && !override_props->all().empty());
    bool try_legacy_slow = (g_current && g_current->rendering_path == Camera::DeferredLighting &&
                            !g_current->orthographic && material->queue() <= 2500);
    if (try_legacy_slow && !extra_keywords && draw_plan_enabled()) {
        const LegacyCachedResult r = draw_legacy_prepass_cached(
            material, sd, *sub, world, mc.call, renderer, nullptr, 0, has_overrides ? override_props : nullptr, tcache,
            world_idx);
        if (r == LegacyCachedResult::Handled) return;
        if (r == LegacyCachedResult::NotLegacy) try_legacy_slow = false;
    }
    const BakedLightmap map = lightmaps().empty() ? BakedLightmap{} : baked_lightmap(renderer);
    if (!try_legacy_slow) {
        if (try_submit_mesh_pass_plan(material, sd, *sub, world, mc.call, extra_keywords, nullptr, 0, tcache,
                                      world_idx, has_overrides ? override_props : nullptr, renderer,
                                      map.color ? &map : nullptr, (!skinned && !source) ? mesh : nullptr,
                                      (!skinned && !source) ? submesh : -1))
            return;
    }
    const std::vector<std::string>* kws = merge_keywords(material->keywords, extra_keywords);
    Props props{override_props, &material->props, &sd, nullptr};
    DrawEnv env = make_env(world);
    const std::vector<std::string>* baked_keywords = nullptr;
    PropertySheet values;
    std::vector<std::string> baked;
    if (map.color) {
        if (override_props) values = *override_props;
        baked = *kws;
        bind_lightmap(map, renderer, values, baked);
        props.mpb = &values;
        baked_keywords = &baked;
    }
    if (try_legacy_slow && draw_legacy_prepass(sd, *sub, props, *kws, env, mc.call, baked_keywords)) {
        return;
    }
    flush_opaque_forward_add_fast();
    flush_legacy_prepass_fast();
    for (const ShaderPass& pass : sub->passes) {
        if (!pass_drawn_by_camera(pass)) continue;
        if (light_mode_of(pass) == LightMode::ForwardBase) {
            draw_pass_lit(material, sd, *sub, pass, props, *kws, env, mc.call, baked_keywords);
            continue;
        }
        draw_pass(sd, pass, props, baked_keywords ? *baked_keywords : *kws, env, mc.call);
    }
}

void submit_mesh_draw(Mesh* mesh, int submesh, const Matrix4& world, Material* material,
                      const PropertySheet* override_props, const std::vector<std::string>* extra_keywords,
                      const gfx::VertexStream* skinned) {
    sync_deferred_blit_for_draw();
    detail::MeshCall mc;
    detail::submit_mesh_draw_cached(mc, mesh, submesh, world, material, override_props, extra_keywords, skinned, nullptr,
                                    detail::TransformWorldCache::kInvalid);
}

bool detail::transient_overrides_active() { return g_stencil_override != nullptr || g_light_scissor_active; }

detail::ScopedClearTransientOverrides::ScopedClearTransientOverrides()
    : saved_stencil(g_stencil_override),
      saved_reserved_stencil(g_reserved_stencil_bits),
      saved_light_scissor(g_light_scissor_active) {
    g_stencil_override = nullptr;
    g_reserved_stencil_bits = 0;
    g_light_scissor_active = false;
}

detail::ScopedClearTransientOverrides::~ScopedClearTransientOverrides() {
    g_stencil_override = saved_stencil;
    g_reserved_stencil_bits = saved_reserved_stencil;
    g_light_scissor_active = saved_light_scissor;
}

uint64_t detail::pass_draw_plan_builds_for_test() { return g_pass_draw_plan_builds; }

namespace {

uint64_t g_blit_fast_path_hits = 0;

// Dedicated CamEnv for Graphics.Blit (view = I, proj = ortho(0,1,0,1,-1,100)).
// Avoids mutating g_gl and calling touch_gl() twice per blit, keeping scene CamEnv and every
// scene PassDrawPlan's last_cam_ver hot across post-processing blits.
const CamEnv& blit_cam_env() {
    static CamEnv s_cam;
    static bool s_inited = false;
    static bool s_want_hdr_allow = false;
    static uint32_t s_cam_creation = 0;
    static uint64_t s_blit_ver = 0;
    const bool cur_allow_hdr = (g_current && !g_current->is_destroyed() && g_current->allow_hdr);
    const uint32_t cur_cam_creation = (g_current && !g_current->is_destroyed()) ? g_current->creation : 0u;
    const bool cam_changed = (s_cam.camera != g_current || s_cam_creation != cur_cam_creation);
    const bool state_changed = !s_inited || s_cam.into_texture != g_target_is_texture ||
                               s_cam.target_w != g_target_w || s_cam.target_h != g_target_h || cam_changed;
    if (state_changed) {
        if (!s_inited) {
            s_cam.view = Matrix4::identity();
            s_cam.inv_v = Matrix4::identity();
            s_cam.has_inv_v = true;
            s_cam.proj_gl = Matrix4::ortho(0, 1, 0, 1, -1, 100);
            s_inited = true;
        }
        s_cam.gl_ver = (uint64_t(1) << 62) | (++s_blit_ver);
        s_cam.into_texture = g_target_is_texture;
        s_cam.proj_gpu = gpu_projection(s_cam.proj_gl, g_target_is_texture);
        s_cam.vp = s_cam.proj_gpu * s_cam.view;
        s_cam.has_inv_proj_gl = false;
        s_cam.target_w = g_target_w;
        s_cam.target_h = g_target_h;
        s_cam.camera = g_current;
        s_cam_creation = cur_cam_creation;
    }
    if (state_changed || s_want_hdr_allow != cur_allow_hdr) {
        s_want_hdr_allow = cur_allow_hdr;
        s_cam.want_hdr = cur_allow_hdr && camera_effect_format(g_current) != fmt::R8G8B8A8_UNorm;
    }
    const uint64_t tgen = transform_change_generation();
    if (state_changed || s_cam.camera_pos_tgen != tgen) {
        s_cam.camera = g_current;
        s_cam.camera_pos_tgen = tgen;
        Vector3 p{0, 0, 0};
        if (s_cam.camera && !s_cam.camera->is_destroyed()) {
            if (s_cam.camera->has_custom_world_to_camera) {
                const Matrix4 inv = s_cam.camera->custom_world_to_camera.inverse();
                p = {inv.m[12], inv.m[13], inv.m[14]};
            } else if (s_cam.camera->game_object && s_cam.camera->game_object->transform()) {
                p = s_cam.camera->game_object->transform()->position();
            }
        }
        if (s_cam.camera_pos_ver == 0 || std::memcmp(&s_cam.camera_pos, &p, sizeof(p)) != 0) {
            s_cam.camera_pos = p;
            ++s_cam.camera_pos_ver;
        }
    }
    return s_cam;
}

}  // namespace

uint64_t detail::blit_fast_path_hits_for_test() { return g_blit_fast_path_hits; }

bool detail::try_submit_blit_pass_plan(Material* material, int pass_index, const gfx::DrawCall& call) {
    gfx::Device* dev = device();
    if (!dev || !draw_plan_enabled() || g_lit_block != nullptr) return false;
    if (!material || material->is_destroyed() || !material->shader || material->shader->is_destroyed() ||
        !material->shader->data)
        return false;
    const ShaderData& sd = *material->shader->data;
    const SubShader* sub = sd.active();
    if (!sub) return false;
    const size_t n_passes = sub->passes.size();
    if (n_passes == 0) return true;
    size_t first = 0, last = n_passes - 1;
    if (pass_index >= 0) {
        if (size_t(pass_index) >= n_passes) return true;  // out-of-range pass: draw_immediate_raw draws nothing
        first = last = size_t(pass_index);
    }
    if (last >= size_t(Material::BlitPassCache::kMaxPasses)) return false;
    // Validate every pass we would run before submitting any draw so unsupported passes (GrabPass/UsePass)
    // cleanly fall back to draw_immediate_raw.
    for (size_t pi = first; pi <= last; ++pi) {
        if (sub->passes[pi].type != 0) return false;
    }

    if (!material->pass_cache_) material->pass_cache_ = std::make_unique<Material::PassCaches>();
    auto& bc_ptr = material->pass_cache_->blit_pass;
    if (!bc_ptr) bc_ptr.reset(new Material::BlitPassCache());
    Material::BlitPassCache& bc = *bc_ptr;
    const uint64_t ggen = global_keywords_generation();
    const uint32_t pcount = uint32_t(n_passes);
    if (bc.dev != dev || bc.shader_id != material->shader->instance_id || bc.sd != &sd || bc.sub != sub ||
        bc.global_kw_gen != ggen || bc.mat_kw_ver != material->keywords_version ||
        bc.mat_kw_count != material->keywords.size() || bc.pass_count != pcount) {
        bc = Material::BlitPassCache{};
        bc.dev = dev;
        bc.shader_id = material->shader->instance_id;
        bc.sd = &sd;
        bc.sub = sub;
        bc.global_kw_gen = ggen;
        bc.mat_kw_ver = material->keywords_version;
        bc.mat_kw_count = material->keywords.size();
        bc.pass_count = pcount;
    }

    sync_deferred_blit_for_draw();
    flush_opaque_forward_add_fast();
    const CamEnv& cam = blit_cam_env();
    static const Matrix4 kIdentity = Matrix4::identity();
    for (size_t pi = first; pi <= last; ++pi) {
        const ShaderPass& pass = sub->passes[pi];
        auto& pslot = bc.passes[pi];
        if (pslot.resolved &&
            (pass.vs.cache.get() != pslot.pass_vs_cache || pass.ps.cache.get() != pslot.pass_ps_cache ||
             pass.vs.variants.size() != pslot.pass_vs_n || pass.ps.variants.size() != pslot.pass_ps_n ||
             (pslot.valid && (pslot.pc.vs->program.get() != pslot.resolved_vs_prog ||
                              pslot.pc.ps->program.get() != pslot.resolved_ps_prog)))) {
            pslot = Material::BlitPassCache::PassSlot{};
        }
        if (!pslot.resolved) {
            pslot.resolved = true;
            pslot.pass_vs_cache = pass.vs.cache.get();
            pslot.pass_ps_cache = pass.ps.cache.get();
            pslot.pass_vs_n = pass.vs.variants.size();
            pslot.pass_ps_n = pass.ps.variants.size();
            const ProgramVariant* vs = select_variant(sd, pass.vs, material->keywords);
            const ProgramVariant* ps = select_variant(sd, pass.ps, material->keywords);
            if (vs && ps) {
                PairPrograms pp = pair_programs(*vs, *ps);
                if (pp.vs && pp.ps) {
                    pslot.pc.vs = vs;
                    pslot.pc.ps = ps;
                    pslot.pc.programs = pp;
                    pslot.pc.single_pass_index = int32_t(pi);
                    pslot.pc.valid_single_pass = true;
                    pslot.pc.lit = false;
                    pslot.resolved_vs_prog = vs->program.get();
                    pslot.resolved_ps_prog = ps->program.get();
                    pslot.valid = true;
                }
            }
        }
        if (!pslot.valid) continue;
        execute_pass_draw_plan_runs(dev, material, sd, pass, pslot.pc, DrawPlanKind::Direct, nullptr, kIdentity, call,
                                    /*world_is_identity=*/true, nullptr, nullptr, 0, &cam);
    }
    ++g_blit_fast_path_hits;
    return true;
}

namespace {

std::unique_ptr<Material::PassDrawPlan, Material::PassDrawPlanDeleter> clone_draw_plan(
    const Material::PassDrawPlan* src_plan, const Material& src, const Material& dst) {
    if (!src_plan || src_plan->mat_layout_ver != src.props.layout_version()) return nullptr;
    auto* copy = new Material::PassDrawPlan(*src_plan);
    copy->refresh_borrowed_cbs();
    copy->mat_layout_ver = dst.props.layout_version();
    copy->mat_props_ver = (src_plan->mat_props_ver == src.props.value_version()) ? dst.props.value_version() : 0;
    const uint64_t src_tex_ver = src.props.texture_version();
    const uint64_t dst_tex_ver = dst.props.texture_version();
    for (auto& tp : copy->textures) {
        if (tp.kind == Material::PassDrawPlan::TexPlan::MatProp && tp.cached_valid) {
            if (tp.cached_props_ver == src_tex_ver) tp.cached_props_ver = dst_tex_ver;
            else tp.cached_valid = false;
        }
    }
    return std::unique_ptr<Material::PassDrawPlan, Material::PassDrawPlanDeleter>(copy);
}

void clone_pass_cache(const Material::PassCache& src_pc, Material::PassCache& dst_pc, const Material& src,
                      const Material& dst) {
    dst_pc.global_kw_gen = src_pc.global_kw_gen;
    dst_pc.mat_kw_ver = src_pc.mat_kw_ver;
    dst_pc.sd = src_pc.sd;
    dst_pc.sub = src_pc.sub;
    dst_pc.dev = src_pc.dev;
    dst_pc.vs = src_pc.vs;
    dst_pc.ps = src_pc.ps;
    dst_pc.programs = src_pc.programs;
    dst_pc.mat_kw_count = src_pc.mat_kw_count;
    dst_pc.shader_id = src_pc.shader_id;
    dst_pc.single_pass_index = src_pc.single_pass_index;
    dst_pc.grab_pass_index = src_pc.grab_pass_index;
    dst_pc.camera_pass_only = src_pc.camera_pass_only;
    dst_pc.valid_single_pass = src_pc.valid_single_pass;
    dst_pc.batch_checked = src_pc.batch_checked;
    dst_pc.allows_cpu_xform = src_pc.allows_cpu_xform;
    dst_pc.allows_sprite_cpu_xform = src_pc.allows_sprite_cpu_xform;
    dst_pc.allows_geom_batch = src_pc.allows_geom_batch;
    dst_pc.fwdadd_batch_state = src_pc.fwdadd_batch_state;
    dst_pc.drawable_pass_checked = src_pc.drawable_pass_checked;
    dst_pc.has_drawable_pass = src_pc.has_drawable_pass;
    dst_pc.lit_base = src_pc.lit_base;
    dst_pc.light_reads = src_pc.light_reads;
    dst_pc.lit = src_pc.lit;
    dst_pc.vs_channel_mask = src_pc.vs_channel_mask;
    std::memcpy(dst_pc.cpu_xform_order, src_pc.cpu_xform_order, sizeof(dst_pc.cpu_xform_order));
    dst_pc.plan_direct = clone_draw_plan(src_pc.plan_direct.get(), src, dst);
    dst_pc.plan_sprite = clone_draw_plan(src_pc.plan_sprite.get(), src, dst);
    dst_pc.plan_particle = clone_draw_plan(src_pc.plan_particle.get(), src, dst);
    dst_pc.plan_particle_tex = clone_draw_plan(src_pc.plan_particle_tex.get(), src, dst);
}

}  // namespace

void clone_material_pass_caches(const Material& src, Material& dst) {
    if (!src.pass_cache_) return;
    const Material::PassCaches& sc = *src.pass_cache_;
    auto dc_ptr = std::make_unique<Material::PassCaches>();
    Material::PassCaches& dc = *dc_ptr;
    for (int i = 0; i < 2; ++i) clone_pass_cache(sc.slots[i], dc.slots[i], src, dst);
    dc.slot1_extra_kw = sc.slot1_extra_kw;
    for (int i = 0; i < 2; ++i) dc.lit_class[i] = sc.lit_class[i];
    dc.lit_class_next = sc.lit_class_next;
    dc.opaque_coalesce_shader_id = sc.opaque_coalesce_shader_id;
    dc.opaque_coalesce_sd = sc.opaque_coalesce_sd;
    dc.opaque_coalesce_sub = sc.opaque_coalesce_sub;
    dc.opaque_coalesce_props_ver =
        (sc.opaque_coalesce_props_ver == src.props.value_version()) ? dst.props.value_version() : ~uint64_t(0);
    dc.opaque_coalesce_global_ver = sc.opaque_coalesce_global_ver;
    dc.opaque_coalesce_queue = sc.opaque_coalesce_queue;
    dc.opaque_coalesce_deferred = sc.opaque_coalesce_deferred;
    dc.opaque_coalesce_ok = sc.opaque_coalesce_ok;
    dc.opaque_coalesce_state_dynamic = sc.opaque_coalesce_state_dynamic;

    if (sc.lit) {
        const Material::LitPasses& sl = *sc.lit;
        auto* dl = new Material::LitPasses();
        dl->shader_id = sl.shader_id;
        dl->sd = sl.sd;
        dl->sub = sl.sub;
        dl->dev = sl.dev;
        dl->global_kw_gen = sl.global_kw_gen;
        dl->mat_kw_ver = sl.mat_kw_ver;
        dl->mat_kw_count = sl.mat_kw_count;
        dl->base_index = sl.base_index;
        dl->add_index = sl.add_index;
        for (int i = 0; i < Material::LitPasses::kEntries; ++i) {
            dl->resolved[i] = sl.resolved[i];
            if (sl.resolved[i]) clone_pass_cache(sl.entries[i], dl->entries[i], src, dst);
        }
        dl->onepass_checked = sl.onepass_checked;
        dl->onepass_mode = sl.onepass_mode;
        dl->allows_lit_sprite_batch = sl.allows_lit_sprite_batch;
        for (int i = 0; i < 2; ++i) {
            dl->sprite_spot_pair[i] = sl.sprite_spot_pair[i];
            dl->sprite_grid_vs_checked[i] = sl.sprite_grid_vs_checked[i];
            dl->sprite_grid_vs[i] = sl.sprite_grid_vs[i];
            for (int j = 0; j < 2; ++j) dl->sprite_grid_pair[i][j] = sl.sprite_grid_pair[i][j];
        }
        dc.lit.reset(dl);
    }

    if (sc.legacy_prepass) {
        const Material::LegacyPrepassCache& slp = *sc.legacy_prepass;
        auto* dlp = new Material::LegacyPrepassCache();
        dlp->dev = slp.dev;
        dlp->sd = slp.sd;
        dlp->sub = slp.sub;
        dlp->shader_id = slp.shader_id;
        dlp->global_kw_gen = slp.global_kw_gen;
        dlp->mat_kw_ver = slp.mat_kw_ver;
        dlp->mat_kw_count = slp.mat_kw_count;
        dlp->base_idx = slp.base_idx;
        dlp->final_idx = slp.final_idx;
        dlp->pass_count = slp.pass_count;
        dlp->base_vs_cache = slp.base_vs_cache;
        dlp->base_ps_cache = slp.base_ps_cache;
        dlp->final_vs_cache = slp.final_vs_cache;
        dlp->final_ps_cache = slp.final_ps_cache;
        dlp->base_vs_n = slp.base_vs_n;
        dlp->base_ps_n = slp.base_ps_n;
        dlp->final_vs_n = slp.final_vs_n;
        dlp->final_ps_n = slp.final_ps_n;
        dlp->base_resolved_vs_prog = slp.base_resolved_vs_prog;
        dlp->base_resolved_ps_prog = slp.base_resolved_ps_prog;
        dlp->base_resolved = slp.base_resolved;
        dlp->base_valid = slp.base_valid;
        dlp->base_reads_lightmap = slp.base_reads_lightmap;
        dlp->base_state_valid = slp.base_state_valid;
        dlp->base_state_reads_mat = slp.base_state_reads_mat;
        dlp->base_state_reads_global = slp.base_state_reads_global;
        dlp->base_indexed_gen = slp.base_indexed_gen;
        if (!slp.base_state_reads_mat || slp.base_state_mat_ver == src.props.value_version()) {
            dlp->base_state_mat_ver = dst.props.value_version();
        } else {
            dlp->base_state_valid = false;
            dlp->base_state_mat_ver = 0;
        }
        dlp->base_state_global_ver = slp.base_state_global_ver;
        dlp->base_state_snap = slp.base_state_snap;
        dlp->base_resolved_snap = slp.base_resolved_snap;
        dlp->base_resolved_state = slp.base_resolved_state;
        if (slp.base_resolved) clone_pass_cache(slp.base_pc, dlp->base_pc, src, dst);
        for (int i = 0; i < 16; ++i) {
            if (!slp.finals[i] || !slp.finals[i]->resolved) continue;
            const auto& sf = *slp.finals[i];
            dlp->finals[i] = std::make_unique<Material::LegacyPrepassCache::FinalSlot>();
            auto& df = *dlp->finals[i];
            df.resolved = sf.resolved;
            df.valid = sf.valid;
            df.hdr = sf.hdr;
            df.reads_light_buffer = sf.reads_light_buffer;
            df.reads_normals = sf.reads_normals;
            df.reads_light_uniforms = sf.reads_light_uniforms;
            df.has_any_tex_override = sf.has_any_tex_override;
            df.has_unsupported_override = sf.has_unsupported_override;
            df.has_last_lm = false;
            df.resolved_vs_prog = sf.resolved_vs_prog;
            df.resolved_ps_prog = sf.resolved_ps_prog;
            clone_pass_cache(sf.pc, df.pc, src, dst);
            df.indexed_plan_gen = sf.indexed_plan_gen;
            df.state_snap = sf.state_snap;
            df.index = sf.index;
            df.last_lm_plan_gen = 0;
            df.last_lm_mat_ver = 0;
            df.last_lm_global_ver = 0;
        }
        dc.legacy_prepass.reset(dlp);
    }

    if (sc.multi_pass) {
        const Material::MultiPassCache& sm = *sc.multi_pass;
        auto* dm = new Material::MultiPassCache();
        dm->dev = sm.dev;
        dm->sd = sm.sd;
        dm->sub = sm.sub;
        dm->shader_id = sm.shader_id;
        dm->global_kw_gen = sm.global_kw_gen;
        dm->mat_kw_ver = sm.mat_kw_ver;
        dm->mat_kw_count = sm.mat_kw_count;
        dm->pass_count = sm.pass_count;
        dm->valid = sm.valid;
        dm->count = sm.count;
        for (int i = 0; i < Material::MultiPassCache::kMaxPasses; ++i) dm->pass_idx[i] = sm.pass_idx[i];
        if (sm.valid) {
            for (uint8_t i = 0; i < sm.count; ++i) clone_pass_cache(sm.passes[i], dm->passes[i], src, dst);
        }
        dc.multi_pass.reset(dm);
    }

    dst.pass_cache_ = std::move(dc_ptr);
}

void set_stencil_override(const StencilOverride* override) { g_stencil_override = override; }

void set_reserved_stencil_bits(uint8_t bits) { g_reserved_stencil_bits = bits; }

void apply_engine_stencil(gfx::PipelineState& st, const StencilOverride* override, uint8_t reserved) {
    if (override) {
        st.stencil = override->stencil;
        if (override->color_off) st.blend.write_mask = 0;
        if (override->depth_off) {
            st.ztest = 8;
            st.zwrite = false;
        }
    } else if (reserved && st.stencil.enabled) {
        const uint8_t keep = uint8_t(~reserved);
        st.stencil.ref &= keep;
        st.stencil.read_mask &= keep;
        st.stencil.write_mask &= keep;
    }
}

namespace {

void add_pass_draw_plan_bytes(const Material::PassDrawPlan* p, std::unordered_set<const void*>& seen_shared,
                              HeapBytes& h) {
    if (!p) return;
    h.add(sizeof(Material::PassDrawPlan));
    if (p->layout && seen_shared.insert(p->layout.get()).second) {
        const auto& l = *p->layout;
        h.add(sizeof(Material::PassDrawPlan::Layout));
        h.add(vector_heap_bytes(l.per_cam_env_patches));
        h.add(vector_heap_bytes(l.per_time_env_patches));
        h.add(vector_heap_bytes(l.per_ambient_patches));
        h.add(vector_heap_bytes(l.per_draw_env_patches));
        h.add(vector_heap_bytes(l.per_light_patches));
        h.add(vector_heap_bytes(l.mat_patches));
        h.add(vector_heap_bytes(l.mat_st_patches));
        h.add(vector_heap_bytes(l.inline_samplers));
        h.add(vector_heap_bytes(l.global_patches));
        h.add(vector_heap_bytes(l.read_props));
        h.add(vector_heap_bytes(l.state_props));
        h.add(vector_heap_bytes(l.param_index));
    }
    h.add(vector_heap_bytes(p->cbs));
    for (const auto& cb : p->cbs) {
        h.add(vector_heap_bytes(cb.bytes));
        if (cb.ovr_cache) {
            h.add(sizeof(Material::PassDrawPlan::StageCB::OvrCache));
            for (const auto& e : cb.ovr_cache->slots) h.add(vector_heap_bytes(e.bytes));
        }
    }
    h.add(vector_heap_bytes(p->borrowed_cbs));
    h.add(vector_heap_bytes(p->texel_patches));
    h.add(vector_heap_bytes(p->textures));
    h.add(vector_heap_bytes(p->mat_state_deps));
    h.add(vector_heap_bytes(p->global_deps));
    h.add(vector_heap_bytes(p->global_state_deps));
}

void add_pass_cache_plans(const Material::PassCache& pc, std::unordered_set<const void*>& seen_shared, HeapBytes& h) {
    add_pass_draw_plan_bytes(pc.plan_direct.get(), seen_shared, h);
    add_pass_draw_plan_bytes(pc.plan_sprite.get(), seen_shared, h);
    add_pass_draw_plan_bytes(pc.plan_particle.get(), seen_shared, h);
    add_pass_draw_plan_bytes(pc.plan_particle_tex.get(), seen_shared, h);
}

}  // namespace

void add_material_pass_cache_memory(const Material* m, std::unordered_set<const void*>& seen_shared, HeapBytes& out) {
    if (!m || !m->pass_cache_) return;
    const Material::PassCaches& pc = *m->pass_cache_;
    out.add(sizeof(Material::PassCaches));
    out.add(string_heap_bytes(pc.slot1_extra_kw));
    for (const auto& slot : pc.slots) add_pass_cache_plans(slot, seen_shared, out);
    if (pc.lit) {
        out.add(sizeof(Material::LitPasses));
        for (const auto& e : pc.lit->entries) add_pass_cache_plans(e, seen_shared, out);
    }
    if (pc.legacy_prepass) {
        const auto& lp = *pc.legacy_prepass;
        out.add(sizeof(Material::LegacyPrepassCache));
        add_pass_cache_plans(lp.base_pc, seen_shared, out);
        for (const auto& fs : lp.finals) {
            if (!fs) continue;
            out.add(sizeof(Material::LegacyPrepassCache::FinalSlot));
            add_pass_cache_plans(fs->pc, seen_shared, out);
            if (fs->index && seen_shared.insert(fs->index.get()).second) {
                out.add(sizeof(Material::LegacyPrepassCache::FinalIndex));
                out.add(vector_heap_bytes(fs->index->tex_override_kind));
                out.add(vector_heap_bytes(fs->index->lm_st_slots));
                out.add(vector_heap_bytes(fs->index->lm_hdr_slots));
            }
        }
    }
    if (pc.multi_pass) {
        out.add(sizeof(Material::MultiPassCache));
        for (const auto& mp : pc.multi_pass->passes) add_pass_cache_plans(mp, seen_shared, out);
    }
    if (pc.forward_lightmap) {
        const auto& fl = *pc.forward_lightmap;
        out.add(sizeof(Material::ForwardLightmapCache));
        for (const auto& ms : fl.masks) {
            if (!ms) continue;
            out.add(sizeof(Material::ForwardLightmapCache::MaskSlot));
            for (const auto& ps : ms->passes) {
                add_pass_cache_plans(ps.pc, seen_shared, out);
                if (ps.index && seen_shared.insert(ps.index.get()).second) {
                    out.add(sizeof(Material::ForwardLightmapCache::LmIndex));
                    out.add(vector_heap_bytes(ps.index->tex_override_kind));
                    out.add(vector_heap_bytes(ps.index->lm_st_slots));
                    out.add(vector_heap_bytes(ps.index->lm_hdr_slots));
                }
            }
        }
    }
    if (pc.blit_pass) {
        out.add(sizeof(Material::BlitPassCache));
        for (const auto& bp : pc.blit_pass->passes) add_pass_cache_plans(bp.pc, seen_shared, out);
    }
}

}  // namespace radical::render

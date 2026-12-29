// What renderer.cpp shares with the queue's batching (batching.cpp) and with pass binding (pass_binding.cpp): the
// renderer's matrices and target, the queued draws, the pass a draw prepares and sends, and the batches' ring
// buffers. Not for other areas.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "gfx/device.h"
#ifdef __vita__
#include "core/log.h"
#include "gfx/gxm/gxm.h"
#endif
#include "render/material.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/ring_space.h"
#include "render/shader.h"

namespace radical::render {

class Light;
class Renderer;
struct PrepassLight;

namespace texture_pack {
struct ManifestPass;
}  // namespace texture_pack

namespace detail {

// --- bit-exact comparisons & common sprite property ids ---------------------------------------

inline bool float_bits_equal(float a, float b) {
    uint32_t ua, ub;
    std::memcpy(&ua, &a, sizeof(ua));
    std::memcpy(&ub, &b, sizeof(ub));
    return ua == ub;
}

inline bool color_bits_equal(const Color& a, const Color& b) {
    return std::memcmp(&a, &b, sizeof(Color)) == 0;
}

inline bool color_bits_equal(const Color& c, const uint32_t cached[4]) {
    uint32_t cur[4];
    std::memcpy(cur, &c, 16);
    return ((cur[0] ^ cached[0]) | (cur[1] ^ cached[1]) | (cur[2] ^ cached[2]) | (cur[3] ^ cached[3])) == 0;
}

inline int32_t prop_main_tex() { static int32_t id = property_id("_MainTex"); return id; }
inline int32_t prop_alpha_tex() { static int32_t id = property_id("_AlphaTex"); return id; }
inline int32_t prop_enable_ext_alpha() { static int32_t id = property_id("_EnableExternalAlpha"); return id; }
inline int32_t prop_renderer_color() { static int32_t id = property_id("_RendererColor"); return id; }
inline int32_t prop_flip() { static int32_t id = property_id("_Flip"); return id; }

#ifdef __vita__
inline std::unique_ptr<gfx::Program> compile_gxm_program(gfx::Device* dev, gfx::Stage stage, const char* label,
                                                         const char* source, const gfx::ProgramLayout* layout) {
    for (int attempt = 0; attempt < 2; ++attempt) {
        gfx::gxm::CompileResult r;
        if (!gfx::gxm::compile(stage, source, {}, r, attempt > 0)) {
            RERROR("render", "%s: Cg to GXP failed: %s", label, r.log.c_str());
            return nullptr;
        }
        if (auto p = dev->create_program(stage, r.gxp.data(), r.gxp.size(), layout)) {
            p->debug_name = label;
            return p;
        }
        if (!r.from_cache) return nullptr;
        RWARN("render", "%s: cached GXP rejected by device; compiling again", label);
    }
    return nullptr;
}
#endif

// --- the renderer's state (renderer.cpp) -----------------------------------------------------

struct MatrixState {
    Matrix4 view = Matrix4::identity();
    Matrix4 proj = Matrix4::identity();  // GL-style
    Matrix4 world = Matrix4::identity();
};

extern MatrixState g_gl;
extern uint64_t g_gl_ver;
extern Camera* g_current;
extern int g_frame;
extern bool g_target_is_texture;
extern RenderTexture* g_target_rt;  // the device's colour target now; null: the back buffer
extern int g_target_w, g_target_h;

// --- the queue (Graphics.DrawMesh and the quad batches) ----------------------------------------

struct QuadVertex {
    float pos[3];
    float uv[2];
};

struct QuadBatchData {
    std::vector<QuadVertex> vertices;
    std::vector<uint16_t> indices;
};

struct Queued {
    Mesh* mesh;
    int submesh;
    Matrix4 matrix;
    Material* material;
    int layer;
    Camera* camera;
    PropertySheet props;
    bool has_props;
    uint64_t order;
    int cast_shadows = 1;
    bool receive_shadows = true;
    // Non-null for batched quad runs submitted via quad_batch_flush() instead of a Mesh.
    std::shared_ptr<QuadBatchData> quad_data;
    uint32_t quad_first_vert = 0, quad_vert_count = 0;
    uint32_t quad_first_idx = 0, quad_idx_count = 0;
    float quad_sort_z = 0.0f;
    int quad_page = -1;
    float quad_ku = 1.0f, quad_kv = 1.0f;
    gfx::Sampler quad_sampler;
    bool quad_independent = false;
    Texture2D* quad_stand_in = nullptr;
};
extern std::vector<Queued> g_queue;

// --- what a draw binds ----------------------------------------------------------------------------

// Property ids of the values the engine fills.
struct Builtins {
    enum Kind : uint8_t {
        None = 0,
        ObjectToWorld, WorldToObject, MatrixVP, MatrixV, MatrixInvV, MatrixP, MatrixMVP, MatrixMV,
        WorldTransformParams, Time, SinTime, CosTime, DeltaTime, ProjectionParams, ScreenParams,
        ZBufferParams, OrthoParams, CameraPos, CameraProjection, CameraInvProjection, ColorSpaceDouble,
        ProbesOcclusion, AmbientSky, AmbientEquator, AmbientGround, LightModelAmbient,
    };
    int32_t object_to_world, world_to_object, matrix_vp, matrix_v, matrix_inv_v, matrix_p, matrix_mvp, matrix_mv,
        world_transform_params, time, sin_time, cos_time, delta_time, projection_params, screen_params, zbuffer_params,
        ortho_params, camera_pos, camera_projection, camera_inv_projection, color_space_double, probes_occlusion,
        ambient_sky, ambient_equator, ambient_ground, lightmodel_ambient,
        lod_fade, main_tex,
        glstate_mvp, glstate_mv;
    std::vector<uint8_t> kinds;  // indexed by property_id for O(1) dispatch
    Builtins() {
        auto reg = [&](const char* name, Kind k) -> int32_t {
            int32_t id = property_id(name);
            if (k != None && id >= 0) {
                if (size_t(id) >= kinds.size()) kinds.resize(size_t(id) + 1, None);
                kinds[size_t(id)] = k;
            }
            return id;
        };
        object_to_world = reg("unity_ObjectToWorld", ObjectToWorld);
        world_to_object = reg("unity_WorldToObject", WorldToObject);
        matrix_vp = reg("unity_MatrixVP", MatrixVP);
        matrix_v = reg("unity_MatrixV", MatrixV);
        matrix_inv_v = reg("unity_MatrixInvV", MatrixInvV);
        matrix_p = reg("glstate_matrix_projection", MatrixP);
        matrix_mvp = reg("unity_MatrixMVP", MatrixMVP);
        matrix_mv = reg("unity_MatrixMV", MatrixMV);
        glstate_mvp = reg("glstate_matrix_mvp", MatrixMVP);
        glstate_mv = reg("glstate_matrix_modelview0", MatrixMV);
        world_transform_params = reg("unity_WorldTransformParams", WorldTransformParams);
        time = reg("_Time", Time);
        sin_time = reg("_SinTime", SinTime);
        cos_time = reg("_CosTime", CosTime);
        delta_time = reg("unity_DeltaTime", DeltaTime);
        projection_params = reg("_ProjectionParams", ProjectionParams);
        screen_params = reg("_ScreenParams", ScreenParams);
        zbuffer_params = reg("_ZBufferParams", ZBufferParams);
        ortho_params = reg("unity_OrthoParams", OrthoParams);
        camera_pos = reg("_WorldSpaceCameraPos", CameraPos);
        camera_projection = reg("unity_CameraProjection", CameraProjection);
        camera_inv_projection = reg("unity_CameraInvProjection", CameraInvProjection);
        color_space_double = reg("unity_ColorSpaceDouble", ColorSpaceDouble);
        probes_occlusion = reg("unity_ProbesOcclusion", ProbesOcclusion);
        ambient_sky = reg("unity_AmbientSky", AmbientSky);
        reg("unity_Ambient", AmbientSky);  // legacy Unity 4 / PrePassFinal alias
        ambient_equator = reg("unity_AmbientEquator", AmbientEquator);
        ambient_ground = reg("unity_AmbientGround", AmbientGround);
        lightmodel_ambient = reg("glstate_lightmodel_ambient", LightModelAmbient);
        lod_fade = reg("unity_LODFade", None);
        main_tex = reg("_MainTex", None);
    }
    uint8_t kind_of(int32_t id) const {
        return (id >= 0 && size_t(id) < kinds.size()) ? kinds[size_t(id)] : uint8_t(None);
    }
};
const Builtins& builtins();

// A texture pack's substitution for one draw (render/texture_pack.h): what the device gets for one
// texture property instead of the stand-in's own (empty) texture. The draw's properties are left
// as they are, so values derived from the texture (_TexelSize, _ST) stay the original's.
struct Substitute {
    int32_t prop = -1;            // the property replaced (_MainTex); -1: none
    gfx::Texture* gpu = nullptr;  // bound instead; null with `independent`: the shader's default
    gfx::Sampler sampler;         // the page's (texture_pack::Mapping)
    int page = -1;                // the page pinned for this draw
    bool independent = false;     // the pass was shown not to read it
};

struct Props {
    const PropertySheet* mpb = nullptr;
    const PropertySheet* material = nullptr;
    const ShaderData* shader = nullptr;
    const Substitute* sub = nullptr;
    const Substitute* second = nullptr;

    const Substitute* substitution(int32_t prop) const {
        if (prop < 0) return nullptr;
        if (sub && sub->prop == prop) return sub;
        return second && second->prop == prop ? second : nullptr;
    }
};

struct TransformWorldCache;

struct CamEnv {
    uint64_t gl_ver = 0;
    Matrix4 view = Matrix4::identity();
    Matrix4 proj_gl = Matrix4::identity();
    Matrix4 proj_gpu = Matrix4::identity();
    Matrix4 vp = Matrix4::identity();
    mutable bool has_inv_v = false;
    mutable bool has_inv_proj_gl = false;
    mutable Matrix4 inv_v = Matrix4::identity();
    mutable Matrix4 inv_proj_gl = Matrix4::identity();
    bool into_texture = false;
    bool want_hdr = false;
    int target_w = 0, target_h = 0;
    const Camera* camera = nullptr;
    Vector3 camera_pos = {0, 0, 0};
    uint64_t camera_pos_ver = 0;
    uint64_t camera_pos_tgen = ~uint64_t(0);

    const Matrix4& view_inverse() const {
        if (!has_inv_v) {
            inv_v = view.inverse();
            has_inv_v = true;
        }
        return inv_v;
    }
    const Matrix4& proj_gl_inverse() const {
        if (!has_inv_proj_gl) {
            inv_proj_gl = proj_gl.inverse();
            has_inv_proj_gl = true;
        }
        return inv_proj_gl;
    }
};

extern const CamEnv kDefaultCamEnv;

struct DrawEnv {
    Matrix4 world = Matrix4::identity();
    const CamEnv* cam = &kDefaultCamEnv;
    bool into_texture = false;
    bool neg_det = false;
};

DrawEnv make_env(const Matrix4& world);

// Everything one pass of a draw sends to the device apart from its geometry, in the order it's
// sent: per stage (vertex, then fragment) its constant buffers, its textures each with its
// sampler, its inline samplers; then the programs and the pipeline state.
struct PreparedPass {
    struct Constants {
        gfx::Stage stage;
        int slot;
        size_t offset, size;  // in data
        uint64_t version = 0;
    };
    struct Tex {
        gfx::Stage stage;
        int slot;
        gfx::Texture* texture;
        int sampler_slot;  // -1: none
        gfx::Sampler sampler;
    };
    struct Samp {
        gfx::Stage stage;
        int slot;
        gfx::Sampler sampler;
    };
    const ProgramVariant* vs = nullptr;
    const ProgramVariant* ps = nullptr;
    PairPrograms programs;  // the device programs the pair runs (render/shader.h)
    gfx::PipelineState state;
    std::vector<Constants> constants;
    std::vector<uint8_t> data;
    std::vector<Tex> textures;
    std::vector<Samp> samplers;

    void clear() {
        vs = ps = nullptr;
        programs = PairPrograms();
        constants.clear();
        data.clear();
        textures.clear();
        samplers.clear();
    }
};

// Active PreparedPasses whose raw gfx::Texture* entries have not yet been submitted to the device
// (pending draw batch, candidate pass being built, or same-matrix batch pass). Reclaim skips any
// texture referenced here so uploading a later item's texture cannot evict an unsubmitted batch's
// texture before submission.
extern std::vector<const PreparedPass*> g_pending_passes;

struct ScopedPendingPass {
    explicit ScopedPendingPass(const PreparedPass* pp) { g_pending_passes.push_back(pp); }
    ~ScopedPendingPass() { g_pending_passes.pop_back(); }
    ScopedPendingPass(const ScopedPendingPass&) = delete;
    ScopedPendingPass& operator=(const ScopedPendingPass&) = delete;
};

// True when both send exactly the same to the device.
bool same_pass(const PreparedPass& a, const PreparedPass& b);
// What draw_pass would send for this pass; false if the pass draws nothing.
bool prepare_pass(const ShaderData& sd, const ShaderPass& pass, const Props& props, const std::vector<std::string>& keywords,
                  const DrawEnv& env, PreparedPass& out);
// Sends a prepared pass and draws geometry with it.
void submit_pass(const PreparedPass& pp, gfx::DrawCall geometry);
void submit_pass_ranges(const PreparedPass& pp, gfx::DrawCall geometry, const gfx::DrawIndexRange* ranges,
                        size_t range_count);
// Draws geometry with one pass. `geometry` has the vertex/index part of the call filled.
// Returns true iff a GPU geometry draw was actually emitted (GrabPass returns false).
bool draw_pass(const ShaderData& sd, const ShaderPass& pass, const Props& props, const std::vector<std::string>& keywords,
               const DrawEnv& env, gfx::DrawCall geometry);
// Whether a camera pass is drawn lit for this camera (pass_binding.cpp).
bool pass_drawn_lit(const Material* mat, const ShaderData& sd, const SubShader& sub, const ShaderPass& pass,
                    const std::vector<std::string>& keywords);
// Draws a ForwardBase pass as Unity's forward path does (pass_binding.cpp).
// Returns true iff at least one pass actually emitted a GPU draw.
bool draw_pass_lit(const Material* mat, const ShaderData& sd, const SubShader& sub, const ShaderPass& base,
                   const Props& props, const std::vector<std::string>& keywords, const DrawEnv& env,
                   const gfx::DrawCall& call, const std::vector<std::string>* baked_keywords = nullptr,
                   const gfx::DrawIndexRange* ranges = nullptr, size_t range_count = 0);
bool pass_drawn_by_camera(const ShaderPass& p);

// Queued forward lights and prepass finals outlive the submitting renderer.
// Own the secondary bytes like the queued default constant buffers.
struct SavedUniformBuffer {
    gfx::UniformBufferBinding binding;
    std::vector<uint8_t> bytes;
    std::unique_ptr<SavedUniformBuffer> next;
    explicit SavedUniformBuffer(const gfx::UniformBufferBinding& src) : binding(src), bytes(src.size) {
        std::memcpy(bytes.data(), src.data, src.size);
        binding.data = bytes.data();
        if (src.next) {
            next = std::make_unique<SavedUniformBuffer>(*src.next);
            binding.next = &next->binding;
        }
    }
};

// A mesh draw call and the attribute list it points at.
struct MeshCall {
    gfx::DrawCall call;
    gfx::VertexAttrib attribs[Mesh::kChannels];
};

// A legacy pass group owns the camera depth until its final draws have been submitted.
struct LegacyTargets {
    gfx::Texture* buffer = nullptr;
    gfx::Texture* normals = nullptr;
};
struct LegacyFinalCB {
    gfx::Stage stage = gfx::Stage::Vertex;
    int slot = 0;
    const void* data = nullptr;
    uint32_t size = 0;
    uint64_t version = 0;
};
struct LegacyFinalSubmission {
    gfx::Program* vs = nullptr;
    gfx::Program* ps = nullptr;
    gfx::PipelineState state{};
    const LegacyFinalCB* cbs = nullptr;
    uint32_t cb_count = 0;
    const PreparedPass::Tex* textures = nullptr;
    uint32_t tex_count = 0;
    const PreparedPass::Samp* samplers = nullptr;
    uint32_t smp_count = 0;
};
LegacyTargets legacy_targets(const CamEnv& env, const std::vector<PrepassLight>& lights, bool hdr, bool sample_normals,
                             uint64_t lights_ver = 0);
uint64_t pass_draw_plan_builds_for_test();
bool legacy_prepass_active(const CamEnv& env);
bool material_uses_legacy_prepass(const Material* material);
bool material_needs_legacy_prepass_targets(const Material* material, const Renderer* renderer, bool want_hdr,
                                           bool has_lights);
bool material_needs_legacy_prepass_targets_mask(const Material* material, uint8_t lm_mask, bool want_hdr,
                                                bool has_lights);
// True when `material` is a non-stencil, non-blended, ZWrite-on opaque material (queue <= 2500)
// whose static-batched draws with identical mesh/material/lightmap/receiver state can be grouped
// and submitted as coalesced index ranges.
bool material_is_opaque_coalesceable(Material* material);
// Cached 3D dynamic mesh batching eligibility flags for `material` (pass_binding.cpp).
constexpr uint8_t kDynBatch3dAllowed = 1u << 0;
constexpr uint8_t kDynBatch3dForwardLit = 1u << 1;
constexpr uint8_t kDynBatch3dLegacy = 1u << 2;
constexpr uint8_t kDynBatch3dForwardAddAllowed = 1u << 5;
constexpr uint8_t kInstanceForwardAddRows = 1u << 6;
uint8_t material_dynamic_batch_3d_flags(Material* material);
uint8_t material_dynamic_batch_3d_flags(Material* material, OnePassLightMode* out_onepass);
OnePassLightMode material_lit_onepass_mode(Material* material);
// Submits a pre-built indexed DrawCall (e.g., dynamically batched world-space 3D meshes) through
// Legacy Deferred, Forward PassDrawPlan, or generic pass submission with `world`.
void submit_mesh_draw_call(const gfx::DrawCall& call, const Matrix4& world, Material* material);
// Submits a run of coalesced indexed draw ranges sharing `mesh`, `base_call`, `world`, and `material`.
void submit_mesh_draw_runs(Mesh* mesh, const gfx::DrawCall& base_call, const gfx::DrawIndexRange* ranges,
                           size_t range_count, const Matrix4& world, Material* material,
                           TransformWorldCache* tcache = nullptr, uint32_t world_idx = ~uint32_t(0));
// Same as `submit_mesh_draw`, forwarding an optional `TransformWorldCache` slot so shaders reading
// `unity_WorldToObject` reuse the lazily cached world inverse for static transforms. Reuse the
// same scratch across synchronous scene draws. Mesh::geometry overwrites every active stream,
// attribute and index field. Deferred passes snapshot their geometry before returning.
void submit_mesh_draw_cached(MeshCall& mc, Mesh* mesh, int submesh, const Matrix4& world, Material* material,
                             const PropertySheet* override_props, const std::vector<std::string>* extra_keywords,
                             const gfx::VertexStream* skinned, TransformWorldCache* tcache, uint32_t world_idx,
                             gfx::VertexSource* source = nullptr);
bool material_may_skin(const Material* mat, size_t bones);
// Draws a single-pass Unlit skybox using the material's PassDrawPlan cache. Returns false if the
// skybox requires a non-2D texture or cannot use the plan path (caller skips or falls back).
bool submit_skybox_draw(Material* mat, const CamEnv& sky, const gfx::DrawCall& call);
float parse_render_scale(const char* env_value);
void compute_scaled_rt_size(int base_w, int base_h, float scale, int align, int& out_w, int& out_h);
void legacy_prepass_begin_depth();
void legacy_prepass_enqueue_final(const LegacyFinalSubmission& sub, const gfx::DrawCall& geometry);
void legacy_prepass_enqueue_final_runs(const LegacyFinalSubmission& sub, const gfx::DrawCall& geometry,
                                       const gfx::DrawIndexRange* ranges, size_t range_count);
void submit_legacy_prepass(const PreparedPass& base, PreparedPass&& final, const gfx::DrawCall& geometry);
bool legacy_texture_pending(const gfx::Texture* texture);

inline bool mesh_geometry(Mesh* mesh, int submesh, MeshCall& mc) {
    return mesh && mesh->geometry(submesh, mc.call, mc.attribs);
}

// A queued draw as one camera draws it: the queue entry stays as it was queued; a texture pack's
// substitution lives here, with the page copy of the mesh it draws (held until the camera is done).
struct Item {
    Queued* q = nullptr;
    Mesh* mesh = nullptr;    // what the passes that bind _MainTex draw: q->mesh, or its page copy
    Mesh* source = nullptr;  // what every other pass draws: q->mesh as it is
    Substitute sub;
    std::shared_ptr<Mesh> hold;
    Texture2D* stand_in = nullptr;
};

struct ShadowTile {
    Matrix4 world_to_clip{};
    Vector4 bias{};  // caster depth bias (<= 0), caster normal bias, tile size, soft flag
    Vector4 split{};  // StableFit sphere (xyz, radius squared), or CloseFit far plane
};
struct LegacyShadow {
    const Light* light = nullptr;
    gfx::Texture* map = nullptr;
    ShadowTile tiles[4]{};
    int count = 1;
    bool stable = false;
    Vector4 fade{};  // centre and eye offset (StableFit), or view plane (CloseFit)
    float distance = 0;
};
extern LegacyShadow g_legacy_shadow;
extern LegacyShadow g_legacy_spot_shadow;
inline constexpr int kMaxPointShadows = 8;
struct LegacyPointShadows {
    const Light* lights[kMaxPointShadows]{};
    Vector4 params[kMaxPointShadows]{};  // n*f/(f-n), -n/(f-n), shadow bias, soft flag
    gfx::Texture* map = nullptr;
    int count = 0;
    int face_size = 0;
    float distance = 0;
};
extern LegacyPointShadows g_legacy_point_shadows;
// Fast inline guard for flush_legacy_prepass() / legacy_prepass_active(): true only while deferred
// PrePassFinal draws are queued in legacy_prepass.cpp.
extern bool g_legacy_prepass_has_finals;
using ::radical::render::flush_legacy_prepass;
inline void flush_legacy_prepass_fast() {
    if (__builtin_expect(g_legacy_prepass_has_finals, 0)) ::radical::render::flush_legacy_prepass();
}
// Fast inline guard for opt-in deferred opaque ForwardAdd batching (pass_binding.cpp; enabled via
// RADICAL_OPAQUE_FWDADD_BATCH=1, default OFF): true only while deferred opaque additive light
// passes are queued in the current opaque mesh run on a depth-attached render target.
extern bool g_opaque_fwdadd_has_pending;
void flush_opaque_forward_add();
inline void flush_opaque_forward_add_fast() {
    if (__builtin_expect(g_opaque_fwdadd_has_pending, 0)) flush_opaque_forward_add();
}
bool opaque_forward_add_batch_enabled();
void set_opaque_forward_add_batch_for_test(int mode);
struct ScopedOpaqueForwardAddBatch {
    bool saved_active = false;
    explicit ScopedOpaqueForwardAddBatch(bool enable = true);
    void set_active(bool enable);
    ~ScopedOpaqueForwardAddBatch();
    ScopedOpaqueForwardAddBatch(const ScopedOpaqueForwardAddBatch&) = delete;
    ScopedOpaqueForwardAddBatch& operator=(const ScopedOpaqueForwardAddBatch&) = delete;
};
// Fast inline guard for deferred identity-blit elision (renderer.cpp): true only while a deferred
// Graphics.Blit(src, dst) is pending or the device render target has not yet been synced to g_target_rt.
extern bool g_deferred_blit_or_target_dirty;
void flush_deferred_blit_and_sync_target();
bool transient_overrides_active();
struct ScopedClearTransientOverrides {
    const StencilOverride* saved_stencil = nullptr;
    uint8_t saved_reserved_stencil = 0;
    bool saved_light_scissor = false;
    ScopedClearTransientOverrides();
    ~ScopedClearTransientOverrides();
};
inline void sync_deferred_blit_for_draw() {
    if (__builtin_expect(g_deferred_blit_or_target_dirty, 0)) flush_deferred_blit_and_sync_target();
}
void render_legacy_shadow(Camera* cam, const std::vector<Item>& items);
#ifndef __vita__
void render_forward_shadows(Camera* cam, const std::vector<Item>& items);
#endif
bool material_has_opaque_shadow_caster(const Material* material);
bool render_camera_depth(Camera* cam, const std::vector<Item>& items, gfx::Texture* depth_target);
struct ShadowCutout {
    gfx::Texture* texture = nullptr;  // null for a solid caster
    gfx::Sampler sampler;
    float st[4] = {1, 1, 0, 0};
    float alpha = 1, cutoff = 0.5f;
    bool dither = false;
    float reflectivity = 0;
};
void submit_shadow_caster(const Matrix4& world, gfx::DrawCall geometry, int mode, const ShadowCutout& cutout,
                          const Matrix4* world_inv = nullptr, const float* precomputed_det3 = nullptr);
void submit_depth_only_draw(const Matrix4& world, gfx::DrawCall geometry, uint8_t cull, const ShadowCutout& cutout,
                            const float* precomputed_det3 = nullptr);
// Fast shadow-caster submission for a single submesh (skips DrawEnv/lightmap/keyword merges).
void submit_mesh_shadow_draw(Mesh* mesh, int submesh, const Matrix4& world, const Matrix4* world_inv,
                             const float* precomputed_det3, Material* material,
                             const PropertySheet* override_props, int casting_mode,
                             const gfx::VertexStream* skinned = nullptr);
// Fast PassDrawPlan submission for Graphics.Blit (explicit pass >= 0 or all passes when pass == -1).
// Returns false to fall back to draw_immediate_raw (e.g. GrabPass, UsePass, or pass >= cache cap).
bool try_submit_blit_pass_plan(Material* material, int pass_index, const gfx::DrawCall& call);
uint64_t blit_fast_path_hits_for_test();
// Camera-depth submission for a single opaque submesh (respects ShadowCaster cull/zwrite/cutout).
void submit_camera_depth_draw(Mesh* mesh, int submesh, const Matrix4& world, const float* precomputed_det3,
                              Material* material, const PropertySheet* override_props,
                              const gfx::VertexStream* skinned = nullptr);

// --- texture packs: which draws may leave the stand-in (pass_binding.cpp) -----------------------

enum class PassUse { None, MainTex, Other };
// How a pass reads the stand-in `t`, from the reflection data.
PassUse pass_use(const ProgramVariant* vs, const ProgramVariant* ps, const Texture* t, const Props& p);
// The manifest's declaration for the programs this device runs for a pass; null for none.
const texture_pack::ManifestPass* declaration_for(const ProgramVariant* vs, const ProgramVariant* ps);
bool drawable(const ShaderPass& pass, const ShaderData& sd, const std::vector<std::string>& kw, const ProgramVariant*& vs,
              const ProgramVariant*& ps, PairPrograms* programs = nullptr, bool spot_cookie = false);
// Whether a kZeroIndependent declaration holds for this draw.
bool zero_holds(const texture_pack::ManifestPass& decl, const ProgramVariant* vs, const ProgramVariant* ps, const Props& p);
// A draw of `mesh` with `p`: its texture pack substitution, if _MainTex is a stand-in.
void resolve_pack(Mesh* mesh, int submesh, const ShaderData& sd, int pass_index, const std::vector<std::string>& kw,
                  const Props& p, Item& it);
// Pins the item's page before it is prepared.
void acquire_item(Item& it, Mesh* source_mesh);

// --- batching (batching.cpp) ------------------------------------------------------------------

bool batching_enabled();
// RADICAL_DYNAMIC_BATCHING_3D: Unity-style CPU world-space dynamic batching for contiguous small
// non-skinned MeshRenderers (<= 300 verts, <= 900 attributes). Also requires RADICAL_BATCHING.
bool dynamic_batching_3d_enabled();
void set_dynamic_batching_3d_for_test(int mode);
uint64_t dynamic_batch_3d_batches_for_test();
uint64_t dynamic_batch_3d_draws_for_test();
void reset_dynamic_batch_3d_stats_for_test();
struct DynamicMeshBatchItem {
    const Mesh* mesh = nullptr;
    Matrix4 world = Matrix4::identity();
    bool neg_det = false;
};
bool build_dynamic_mesh_batch_3d(const DynamicMeshBatchItem* items, size_t count,
                                 uint32_t total_verts, uint32_t total_indices,
                                 MeshCall& out_mc, bool allow_rollover = true);
bool draw_dynamic_mesh_batch_3d(const DynamicMeshBatchItem* items, size_t count, Material* material,
                                uint32_t total_verts, uint32_t total_indices);
bool subshader_disables_batching(const SubShader& sub);
// Bit 0: pure canonical_object_transform (no _Flip).
// Bit 1: canonical_object_transform or canonical_object_transform_with_flip (safe when _Flip == (1, 1)).
uint8_t programs_cpu_transform_flags(const ProgramVariant* vs, const ProgramVariant* ps);
// A matrix whose world positions the CPU computes exactly as the GPU does.
bool cpu_exact_matrix(const Matrix4& m);
bool cpu_affine_matrix(const Matrix4& m);

// The batches' vertices and indices: a ring buffer each, written in place (render/ring_space.h).
struct Ring {
    std::unique_ptr<gfx::Buffer> buf;
    RingSpace space;
    uint64_t buffer_gen = 0;
    uint64_t epoch = 1;  // bumped on buffer (re)creation and at rings_end_frame()
};
extern Ring g_ring[2];

size_t ring_reserve(gfx::BufferKind kind, size_t bytes, bool allow_rollover);
// Appends bytes to a ring buffer; returns their offset, or SIZE_MAX if there's no device.
size_t ring_write(gfx::BufferKind kind, const void* data, size_t bytes, bool allow_rollover = true);
// Makes the rings, at the first frame rendered.
void make_rings(gfx::Device* dev);
// After the frame's present: the rings' ranges this frame wrote are fenced, and those the GPU is done with are free.
void rings_end_frame(gfx::Device* dev);

void release_item(Item& it);
// The camera's share of the queue, each draw resolved for it.
std::vector<Item> resolve_queue(Camera* cam);
// Draws the camera's resolved queue in Unity's order, merging what can be merged.
void draw_items(Camera* cam, std::vector<Item>& items);

}  // namespace detail

}  // namespace radical::render

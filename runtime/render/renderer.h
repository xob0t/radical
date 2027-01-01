// Drawing with Unity's semantics: cameras, the per-camera DrawMesh queue, DrawMeshNow,
// Material.SetPass, Graphics.Blit, RenderTexture.active, GL immediate mode and matrices.
#pragma once

#include <functional>
#include <string>
#include <vector>

#include "core/object.h"
#include "render/matrix.h"
#include "render/objects.h"

namespace radical::render {

// The device, with the window sized to the player's screen. Null if there is no GPU.
gfx::Device* device();
// Test-only override for render::device(); pass nullptr to restore gfx::device().
void set_device_for_test(gfx::Device* dev);
// True if any RADICAL_RENDER_SHOT capture failed (e.g. no GPU device or write failure).
bool render_shot_failed();

// --- frame and cameras -------------------------------------------------------------------

// What the player does at the points of a camera's rendering where Unity sends messages.
// The renderer calls them in Unity's order; the player owns message dispatch.
struct CameraHooks {
    std::function<void(Camera*)> pre_cull;       // Camera.onPreCull + OnPreCull, to scripts on the camera
    std::function<void(Camera*)> pre_render;     // Camera.onPreRender + OnPreRender, to scripts on the camera
    std::function<void(Camera*)> render_object;  // OnRenderObject, to every script
    std::function<void(Camera*)> post_render;    // Camera.onPostRender + OnPostRender, to scripts on the camera
    // OnRenderImage chain of the camera's scripts: how many there are, and run number i with
    // (source, destination); destination null means the screen.
    std::function<int(Camera*)> image_effect_count;
    std::function<void(Camera*, int, RenderTexture*, RenderTexture*)> image_effect;
};

// Renders every enabled camera (target-texture cameras first, then by depth) and Screen Space Overlay
// canvases into the back buffer, without presenting it yet (so WaitForEndOfFrame coroutines can read
// back the screen or draw into it before present_frame()). `cameras` are the enabled cameras on active
// GameObjects.
void render_frame_cameras(const std::vector<Camera*>& cameras, const CameraHooks& hooks, const std::string& where);

// Presents the back buffer to the display and finishes the renderer's frame (ring/geometry fences,
// temporary RT pool trim, deferred RenderTexture.Release() sweep, frame counter advance).
void present_frame();

// Convenience for hosts/tests without WaitForEndOfFrame coroutines: render_frame_cameras() followed by
// present_frame().
void render_frame(const std::vector<Camera*>& cameras, const CameraHooks& hooks, const std::string& where);

// Draws one camera's scene (clear and its DrawMesh queue) into its target, without messages,
// image effects or present. For tests.
void render_camera_scene(Camera* cam);

Camera* current_camera();
int frame_number();
// The colour format (GraphicsFormat) a camera with image effects draws its scene into: its tier's HDR format on a
// device with HDR targets, B10G11R11_UFloatPack32 when an HDR camera wants the no-alpha R11G11B10 tier on a device
// without HDR targets (backed by RGBX8 so sampled alpha reads 1), else R8G8B8A8_UNorm.
int32_t camera_effect_format(const Camera* cam);
int32_t camera_effect_format(const Camera* cam, const gfx::Device* dev);

// What scripts asked the renderer to draw, for the stats log.
struct RenderCounters {
    uint64_t draw_mesh = 0;      // Graphics.DrawMesh calls queued
    uint64_t draw_mesh_now = 0;  // Graphics.DrawMeshNow calls
    uint64_t batches = 0;        // draws that merged several queued items
    uint64_t batched_draws = 0;  // the queued items they merged
};
RenderCounters& render_counters();

// Camera geometry: the target size and the pixel rect (x, y from the bottom-left).
void camera_target_size(const Camera* c, int& w, int& h);
Rect camera_pixel_rect(const Camera* c);
Matrix4 camera_world_to_camera(const Camera* c);
// Camera.aspect: the one a script set, else the pixel rect's.
float camera_aspect(const Camera* c);
Matrix4 camera_projection(const Camera* c);  // GL-style
Matrix4 camera_world_to_local(const Camera* c);  // position and rotation only
// A screen point (pixels, origin bottom-left; z the distance from the camera) to world space.
Vector3 camera_screen_to_world(const Camera* c, const Vector3& p);
// The inverses: viewport (0..1 over the pixel rect) and screen pixels; z is the distance in front of the camera along
// its forward axis, in world units (negative behind it), as Unity returns it.
Vector3 camera_world_to_viewport(const Camera* c, const Vector3& p);
Vector3 camera_viewport_to_screen(const Camera* c, const Vector3& v);
// Camera.ScreenPointToRay: from the near plane through the screen point, direction normalized.
// Without a camera, from (x, y, 0) along +z.
void camera_screen_point_to_ray(const Camera* c, float x, float y, Vector3& origin, Vector3& direction);
Matrix4 transform_local_to_world(const Transform* t);
// Single-node local TRS and affine composition onto an existing parent world matrix
// (shared by transform_local_to_world and per-camera parent-matrix caches).
Matrix4 transform_local_matrix(const Transform* c);
Matrix4 compose_transform_local(const Matrix4& parent, const Transform* c);

// The shaders' clock: the seconds since the last Single scene load (Time.timeSinceLevelLoad), which _Time (t/20, t,
// 2t, 3t), _SinTime and _CosTime (t/8, t/4, t/2, t) are made from.
float shader_time();
Matrix4 transform_world_to_local(const Transform* t);

// --- immediate drawing -------------------------------------------------------------------

RenderTexture* active_target();                 // RenderTexture.active
// ScreenCapture.CaptureScreenshot: the back buffer as a PNG at `path`, written once this frame's cameras have drawn.
void request_screenshot(const std::string& path);
void set_active_target(RenderTexture* rt);      // also sets the viewport to the whole target
void unbind_render_target(RenderTexture* rt);   // unbinds if active or bound to the device
Rect pixel_viewport();                          // the viewport, in Unity's pixel coordinates (origin bottom-left)
bool set_pass(Material* m, int pass);           // Material.SetPass
void draw_mesh_now(Mesh* mesh, int submesh, const Matrix4& model, const PropertySheet* override_props = nullptr);
void blit(Texture* src, RenderTexture* dst, Material* mat, int pass);  // mat null: Hidden/BlitCopy
void blit(Texture* src, RenderTexture* dst, Material* mat, int pass, Vector2 scale, Vector2 offset);
// Graphics.BlitMultiTap: every pass of `mat` into `dst`, TEXCOORDi = UV + offsets[i] source texels (renderer.cpp).
void blit_multi_tap(Texture* src, RenderTexture* dst, Material* mat, const Vector2* offsets, int count);

// Graphics.DrawMesh: queued for the frame's cameras (camera null: every camera that draws
// the layer).
void queue_mesh(Mesh* mesh, int submesh, const Matrix4& matrix, Material* mat, int layer, Camera* cam,
                const MaterialPropertyBlock* props, int cast_shadows = 1, bool receive_shadows = true);
// Drops what is queued for no camera in particular before the frame ends (probes).
void discard_frame_queue();

// --- batched quads (Radical.QuadBatch) ---------------------------------------------------
//
// Generic 2D quad batcher: collects textured quads (4 corners 0=RT, 1=RB, 2=LT, 3=LB; triangles
// 0,1,2 and 2,1,3), redirects stand-in textures through the open texture pack without allocating
// per-frame Mesh copies, merges consecutive runs sharing material/page/properties, and submits them
// into the camera's draw queue sorted by z alongside Graphics.DrawMesh calls.
struct QuadPush {
    Texture* texture = nullptr;
    Material* material = nullptr;
    float pos[4][2] = {};
    float uv[4][2] = {};
    float z = 0.0f;
    int32_t color_prop = -1;
    float color[4] = {0, 0, 0, 0};
    int32_t vec_prop = -1;
    float vec[4] = {0, 0, 0, 0};
};
void quad_batch_push(const QuadPush& q);
void quad_batch_draw_now(RenderTexture* target, float half_w, float half_h, const QuadPush& q);
void quad_batch_flush(Camera* camera);
void quad_batch_discard();

// --- GL ----------------------------------------------------------------------------------

void gl_push_matrix();
void gl_pop_matrix();
void gl_load_pixel_matrix(float left, float right, float bottom, float top);
void gl_load_ortho();
void gl_load_identity();
void gl_clear(bool depth, bool color, const Color& c, float z);
void gl_begin(int mode);  // GL.TRIANGLES 4, TRIANGLE_STRIP 5, QUADS 7, LINES 1, LINE_STRIP 2
void gl_vertex(float x, float y, float z);
void gl_texcoord(float x, float y, float z);
void gl_multi_texcoord(int unit, float x, float y, float z);
void gl_color(const Color& c);
void gl_end();
void gl_viewport(const Rect& pixel_rect);

// --- textures ------------------------------------------------------------------------------

// The texture Unity binds for a missing one, by default name ("white", "black", "gray",
// "bump", "red", "").
gfx::Texture* default_texture(const std::string& name);
// RGBA8 rows of a texture or (null) the back buffer, bottom row first (Unity's order).
bool read_back(RenderTexture* rt, int x, int y, int w, int h, std::vector<uint8_t>& rgba);

// GetTemporary / ReleaseTemporary.
RenderTexture* get_temporary(int w, int h, int32_t color_format, int32_t depth_format, int msaa, int mips,
                             uint32_t flags, int dimension, int volume_depth);
void release_temporary(RenderTexture* rt);
void forget_temporary(RenderTexture* rt);
// Minimum idle render frames (~1 s at 60 fps) before proactive headroom reclaim evicts a pooled
// temporary RT (preserving active per-frame pooled RTs; genuine OOM passes min_idle_frames = 0).
inline constexpr uint64_t kProactiveTempRtMinIdleFrames = 60;
// Releases idle temporary RTs to free GPU memory under allocation pressure (returns estimated bytes freed).
size_t reclaim_idle_temporaries(size_t bytes_needed = 0, uint64_t min_idle_frames = 0);
// Pre-allocates the screen camera's post-process temporary RT into the idle pool at scene load.
void prewarm_postfx_temporary_rt();
// Test-only override for the idle temporary RT color-byte budget (0 restores platform default).
void set_temp_rt_budget_for_test(size_t bytes);
void forget_texture_in_renderer(Texture* t);
void forget_textures_in_renderer(const std::vector<const Texture*>& sorted);
// Whether `t` is referenced by a pending PreparedPass or unsubmitted draw batch (so memory
// reclaim must not destroy it before submission).
bool texture_pending_draw(const gfx::Texture* t);
// Marks that at least one RenderTexture has a deferred Release() pending for the next present_frame().
void mark_render_texture_released();
// Drops queued draws that name a destroyed camera, mesh or material (run before every graveyard flush).
void drop_destroyed_references();
struct FrameSweepStats {
    uint64_t rt_release_sweeps = 0;
    uint64_t canvas_camera_sweeps = 0;
};
FrameSweepStats frame_sweep_stats_for_test();
void reset_frame_sweep_stats_for_test();

// Deferred identity-blit elision (renderer.cpp): called by RenderTexture lifecycle and bindings
// so a pending Graphics.Blit(src, dst) with no material is handed off, cancelled, or materialized
// before any conflicting read, write, descriptor mutation, or release.
bool is_deferred_blit_dst(const RenderTexture* rt);
void flush_deferred_blit_for(const RenderTexture* rt);
void on_render_texture_releasing(RenderTexture* rt);
void on_render_texture_retiring(RenderTexture* rt);

struct BlitElisionStats {
    uint64_t deferred = 0;   // identity Graphics.Blit(src, dst) calls deferred
    uint64_t handoffs = 0;   // zero-copy color-attachment handoffs on src release/retire
    uint64_t cancelled = 0;  // deferred blits cancelled (overwritten, dst released, or copy_back round-trip)
    uint64_t flushed = 0;    // deferred blits materialized as real Hidden/BlitCopy draws
};
BlitElisionStats blit_elision_stats_for_test();
void reset_blit_elision_stats_for_test();
// Visits every native Object* referenced by queued draws, staged quads, or active pass overrides (for UnloadUnusedAssets).
void for_each_queued_draw_object(void (*fn)(Object*, void*), void* ctx);

// Batching: whether dynamic draw batching is enabled (true unless RADICAL_BATCHING=0).
bool draw_batching_enabled();
// Batching: whether a pass's programs may be batched at all (they read no SV_VertexID,
// SV_InstanceID, SV_PrimitiveID or other generated per-vertex or per-primitive value).
bool programs_allow_batching(const gfx::Program* vs, const gfx::Program* ps);
// Whether a material's single drawable pass allows merging consecutive transient draws by
// transforming finite float3 positions through an object matrix on the CPU.
// When `flip_is_identity` is true (plain SpriteRenderer draws, which apply flipX/flipY on CPU and
// bind _Flip = (1, 1)), shaders with a leading UnityFlipSprite(position.xy * _Flip.xy) also qualify.
bool material_allows_cpu_transform_batching(const Material* mat, bool camera_pass_only = true,
                                            bool flip_is_identity = false, uint8_t out_order[3] = nullptr);
// When RADICAL_SPRITE_ONEPASS_LIGHTS is active and `mat` is a lit sprite material whose ForwardBase pass
// supports world-space CPU batching of XY-planar SpriteRenderers sharing the same LightBlock, writes its
// OnePassLightMode into `out_mode` and returns true.
enum class OnePassLightMode : uint8_t;
bool material_allows_onepass_lit_sprite_batching(const Material* mat, OnePassLightMode& out_mode);
// Whether a material's single drawable pass allows merging consecutive transient draws that
// already share the same world matrix (e.g. uGUI CanvasRenderers transformed into root Canvas space).
bool material_allows_geometry_batching(const Material* mat, const std::vector<std::string>* extra_keywords = nullptr,
                                       bool camera_pass_only = false);
// Bitmask of Mesh channel indices (0=pos, 1=normal, 2=tangent, 3=color, 4..11=texcoord0..7, 12..13=blend)
// declared as vertex inputs by `mat`'s single drawable pass, or 0xffff when unknown / multi-pass.
uint16_t material_vs_channel_mask(const Material* mat, const std::vector<std::string>* extra_keywords = nullptr,
                                  bool camera_pass_only = false);
// True when any active pass of `mat` writes depth (`ZWrite On`), writes stencil (`write_mask != 0` and any
// non-Keep stencil op), or is a non-normal pass (e.g. GrabPass). Returns true conservatively when unknown.
bool material_writes_depth_or_stencil(const Material* mat, bool camera_pass_only = false);
// True when a plain SpriteRenderer draw (no MaterialPropertyBlock, exact color.a == 0 with bounded finite
// RGB, non-floating-point sprite texture) using `mat` is provably a no-op: verified built-in unlit
// Sprites/Default (bound to Radical's built-in Cg program on Vita, or loaded from Unity's built-in
// resource files with verified COLOR reflection on PC; never a same-name custom shader or port Cg override),
// bounded finite _Color (preventing FP16/FP32 Inf * 0 = NaN), ZWrite Off, no stencil write (accounting for
// any active engine stencil override), and a blend state that leaves dst unchanged for a (0,0,0,0) output.
bool material_allows_zero_alpha_sprite_cull(const Material* mat);
// True when `mat`'s vertex shader may displace vertices away from their CPU mesh positions
// (e.g. TextMeshPro with non-zero _VertexOffsetX/Y, vertex-texture sampling, time-driven VS, or
// non-canonical custom VS). Sets `*out_watch_vertex_offset = true` when _VertexOffsetX/Y was inspected.
bool material_may_displace_ui_vertices(const Material* mat, const std::vector<std::string>* extra_keywords = nullptr,
                                       bool* out_watch_vertex_offset = nullptr);
// Reads resolved float values of _VertexOffsetX and _VertexOffsetY from `mat` (falling back to shader defaults).
void material_vertex_offset(const Material* mat, float& out_x, float& out_y);
// True when `m` is axis-aligned (diagonal 3x3, bottom row 0 0 0 1, finite entries), so
// CPU vertex transform matches GPU mul(unity_ObjectToWorld, float4(p, 1)) bit-for-bit.
bool is_cpu_exact_matrix(const Matrix4& m);
// True when `m` is a finite 3D affine matrix (bottom row 0 0 0 1, all 12 upper entries finite),
// allowing CPU world-space vertex transform for rotated/sheared sprites.
bool is_cpu_affine_matrix(const Matrix4& m);

// --- transient draws (uGUI CanvasRenderer, SpriteRenderer, MeshRenderer) -----------------
// Draws a transient vertex/index buffer through the shared ring buffers and the renderer's
// pass/state/constant pipeline, using the current view/projection and target state.
struct TransientStream {
    gfx::VertexAttrib attrib;
    const void* data = nullptr;
    uint32_t stride = 0;  // bytes per vertex in `data` (copied padded to 4-byte GPU stride)
    uint32_t vertex_count = 0;
};

struct TransientDraw {
    Material* material = nullptr;
    const PropertySheet* override_props = nullptr;
    const std::vector<std::string>* extra_keywords = nullptr;
    Matrix4 world = Matrix4::identity();
    const TransientStream* streams = nullptr;
    int stream_count = 0;
    const void* indices = nullptr;
    uint32_t index_count = 0;
    bool index32 = false;
    gfx::Topology topology = gfx::Topology::Triangles;
    bool camera_pass_only = true;  // true: filter by pass_drawn_by_camera
};

// Returns true if the draw reached the device (a valid material, shader and geometry); false if it was skipped.
bool submit_transient_draw(const TransientDraw& draw);
// Submits a pre-built GPU buffer draw call through the renderer's pass/state/constant pipeline
// without copying geometry into the transient ring buffers.
bool submit_draw_call(Material* material, const PropertySheet* override_props,
                      const std::vector<std::string>* extra_keywords, const Matrix4& world, bool camera_pass_only,
                      const gfx::DrawCall& call);
// Fast path for plain SpriteRenderer draws (no MaterialPropertyBlock, no split alpha texture,
// no secondary textures): supplies _MainTex = main_tex, _EnableExternalAlpha = 0, _RendererColor = 1,
// _Flip = 1 without mutating a temporary PropertySheet, using the material's compiled PassDrawPlan.
namespace detail {
struct TransformWorldCache;
}
bool submit_plain_sprite_draw(Material* material, Texture* main_tex, const Matrix4& world, const gfx::DrawCall& call,
                              bool world_is_identity = false, detail::TransformWorldCache* tcache = nullptr,
                              uint32_t world_idx = 0xffffffffu);
struct SpriteSecondaryTexRef {
    int32_t prop_id = 0;
    Texture* texture = nullptr;
};
// Fast path for SpriteRenderer draws that carry a MaterialPropertyBlock, split alpha texture, and/or
// sprite secondary textures: executes through the material's compiled PassDrawPlan when eligible
// (skipping PropertySheet copy, bind_stage_direct, and unchanged CB/state work; falling back cleanly
// when draw plans are disabled or multi-pass).
bool submit_sprite_draw_with_overrides(Material* material, Texture* main_tex, Texture* alpha_tex,
                                       const SpriteSecondaryTexRef* sec_tex, size_t sec_count,
                                       const PropertySheet* mpb, const Matrix4& world, const gfx::DrawCall& call,
                                       bool world_is_identity = false,
                                       detail::TransformWorldCache* tcache = nullptr,
                                       uint32_t world_idx = 0xffffffffu);
// Fast path for plain ParticleSystemRenderer draws (no MaterialPropertyBlock): uses the material's compiled
// PassDrawPlan with identity world transform, _RendererColor/_Flip defaulting to (1,1,1,1) when absent from
// `material`, and optional Sprites-mode texture-sheet `_MainTex` override (`override_tex`).
bool submit_plain_particle_draw(Material* material, Texture* override_tex, const gfx::DrawCall& call);
// Deferred particles carry world-space normals. Keep camera-dependent eligibility out of the forward pass cache.
bool particle_uses_legacy_prepass(Material* material);
bool submit_legacy_particle_draw(Material* material, const PropertySheet& overrides, const gfx::DrawCall& call);
// Resolves any queued Legacy Deferred final draws before releasing a GPU buffer they may reference.
void flush_legacy_prepass();
// True when `material` has at least one pass that produces GPU work on the active device (a compiled VS+PS
// pair, or a GrabPass when the device supports grabs). Lets callers skip CPU geometry work for skipped shaders.
bool material_has_drawable_pass(Material* material, bool camera_pass_only,
                                const std::vector<std::string>* extra_keywords = nullptr);
// Copies resolved pass/draw-plan caches from `src` to a freshly cloned `dst` Material (whose shader,
// keywords, and PropertySheet entries were just copied verbatim from `src`), avoiding first-draw stalls.
void clone_material_pass_caches(const Material& src, Material& dst);

struct CBParam;
struct ShaderData;
struct SubShader;

// A stencil state the engine imposes on the draws submitted while it is set, over the one the shader declares
// (SpriteMask: masks write their bit, masked sprites test it). `color_off` also turns color writes off;
// `depth_off` makes the draw ignore depth (ZTest Always, no ZWrite).
struct StencilOverride {
    gfx::StencilState stencil;
    bool color_off = false;
    bool depth_off = false;
};

// Cached single-pass shader/CB/texture/state binding for repeated static draws (e.g. CanvasDrawCache).
// Validated against device, material/shader/keyword/property-sheet versions, target state, engine stencil
// override/reserved bits, and texture dimensions; dynamic builtins (matrices, _Time, camera params) are
// updated in place when needed.
// Note: TexSlot/TexelDep/GlobalDep store raw Texture* pointers (including textures sourced from
// global_properties() or Material::props), so callers must invalidate any binding that references a
// retiring Texture/Material before graveyard flush (e.g. forget_texture_in_ui / forget_material_in_ui).
struct CachedDrawBinding {
    struct CB {
        gfx::Stage stage = gfx::Stage::Vertex;
        int slot = -1;
        uint64_t version = 0;
        std::vector<uint8_t> bytes;
    };
    struct EnvParam {
        uint32_t cb_index = 0;
        const CBParam* param = nullptr;
        uint8_t kind = 0;  // Builtins::Kind (used for fast time/camera-pos updates without make_env)
    };
    struct TexSlot {
        gfx::Stage stage = gfx::Stage::Fragment;
        int slot = 0;
        int sampler_slot = -1;
        int32_t prop = -1;
        Texture* tex = nullptr;
        gfx::Texture* default_gpu = nullptr;
    };
    struct InlineSmp {
        gfx::Stage stage = gfx::Stage::Fragment;
        int slot = 0;
        gfx::Sampler sampler;
    };
    struct TexelDep {
        Texture* tex = nullptr;
        int width = 0;
        int height = 0;
    };
    struct GlobalDep {
        int32_t prop = -1;
        bool present = false;
        mutable uint32_t cached_slot = UINT32_MAX;
        mutable uint64_t layout_ver = 0;
        PropValue value;
    };

    const gfx::Device* dev = nullptr;
    const Material* mat = nullptr;
    int32_t shader_id = 0;
    const ShaderData* sd = nullptr;
    const SubShader* sub = nullptr;
    uint64_t global_kw_gen = 0;
    uint64_t mat_kw_ver = 0;
    size_t mat_kw_count = 0;
    std::string extra_kw;
    bool has_extra_kw = false;
    bool camera_pass_only = false;
    uint64_t mat_props_ver = 0;
    mutable uint64_t global_props_ver = 0;
    mutable uint64_t tex_state_gen = 0;
    bool into_texture = false;
    uint8_t reserved_stencil = 0;
    bool has_stencil_override = false;
    StencilOverride stencil_override{};
    bool valid = false;

    bool reads_camera_params = false;
    bool reads_world_or_view = false;
    bool reads_mvp = false;
    Matrix4 world = Matrix4::identity();
    Matrix4 view = Matrix4::identity();
    Matrix4 proj = Matrix4::identity();
    Matrix4 mvp = Matrix4::identity();
    int target_w = 0;
    int target_h = 0;
    const Camera* camera = nullptr;
    float cam_near = 0.0f;
    float cam_far = 0.0f;
    float cam_ortho_size = 0.0f;
    bool cam_ortho = false;
    Vector3 cam_pos{0.0f, 0.0f, 0.0f};
    float last_shader_time = 0.0f;
    float last_delta_time = 0.0f;
    uint64_t last_ambient_ver = 0;

    gfx::Program* vs = nullptr;
    gfx::Program* ps = nullptr;
    gfx::PipelineState state{};
    std::vector<CB> cbs;
    std::vector<EnvParam> env_params;      // matrix / screen / camera-lens builtins
    std::vector<EnvParam> time_params;     // _Time / _SinTime / _CosTime / unity_DeltaTime
    std::vector<EnvParam> cam_pos_params;  // _WorldSpaceCameraPos
    std::vector<EnvParam> ambient_params;  // unity_Ambient* / glstate_lightmodel_ambient
    std::vector<TexSlot> textures;
    std::vector<InlineSmp> inline_samplers;
    std::vector<TexelDep> texel_deps;
    std::vector<GlobalDep> global_deps;

    void clear() {
        valid = false;
        has_stencil_override = false;
        stencil_override = StencilOverride{};
        reads_camera_params = false;
        reads_world_or_view = false;
        reads_mvp = false;
        last_ambient_ver = 0;
        tex_state_gen = 0;
        dev = nullptr;
        mat = nullptr;
        sd = nullptr;
        sub = nullptr;
        vs = nullptr;
        ps = nullptr;
        cbs.clear();
        env_params.clear();
        time_params.clear();
        cam_pos_params.clear();
        ambient_params.clear();
        textures.clear();
        inline_samplers.clear();
        texel_deps.clear();
        global_deps.clear();
    }
};

// Fast check whether `binding`'s material/global/pass/state cache is still valid (meaning the caller
// can skip building `override_props` and pass nullptr to `submit_draw_call_cached`).
bool cached_draw_binding_ready(const CachedDrawBinding& binding, const Material* material,
                               const std::vector<std::string>* extra_keywords, bool camera_pass_only);
// Submits `call` using `binding` when ready, or populates `binding` (from `override_props`) and submits.
// Caller must pass non-null `override_props` whenever `cached_draw_binding_ready` returned false.
// When `prevalidated` is true, the caller has just confirmed `cached_draw_binding_ready(...) == true`
// with no intervening state mutations, avoiding a redundant second validation pass.
// When `env_unchanged` is true (only valid when `prevalidated` is true and `!binding.reads_camera_params`),
// the caller guarantees `world`, view/projection matrices, and target dimensions are identical to the
// last submission of `binding`, avoiding redundant 3x64B matrix comparisons per draw.
bool submit_draw_call_cached(CachedDrawBinding& binding, Material* material, const PropertySheet* override_props,
                             const std::vector<std::string>* extra_keywords, const Matrix4& world,
                             bool camera_pass_only, const gfx::DrawCall& call, bool prevalidated = false,
                             bool env_unchanged = false);
// Snapshots and compares the current GL view/projection matrices, target dimensions, and MVP product.
struct RenderEnvKey {
    Matrix4 view = Matrix4::identity();
    Matrix4 proj = Matrix4::identity();
    Matrix4 mvp = Matrix4::identity();
    int target_w = 0;
    int target_h = 0;
    bool into_texture = false;
    bool valid = false;
    bool mvp_valid = false;
};
struct RenderEnvDelta {
    bool full_same = false;      // view, proj, target_w/h, into_texture, and world all bit-identical
    bool mvp_proj_same = false;  // proj, target_w/h, into_texture, and (cam.vp * world) all bit-identical
};
bool check_and_update_render_env_key(RenderEnvKey& key);
RenderEnvDelta check_and_update_render_env_key(RenderEnvKey& key, Matrix4& last_world, bool& last_world_valid,
                                               const Matrix4& world);
// Reserve one contiguous range. With rollover disabled, never replace an existing ring.
// Fill via map_ring_write/unmap_ring_write or write_buffer before any more ring allocations.
bool reserve_transient_bytes(gfx::BufferKind kind, size_t bytes, bool allow_rollover,
                             gfx::Buffer*& out_buf, uint32_t& out_offset);
// Uploads raw bytes into the transient vertex or index ring buffer (16-byte aligned).
bool upload_transient_bytes(gfx::BufferKind kind, const void* data, size_t bytes,
                            gfx::Buffer*& out_buf, uint32_t& out_offset);
// Monotonic epoch for a transient ring buffer (Vertex or Index): increments whenever the ring
// is (re)created or `rings_end_frame()` closes the current frame's open range. While the epoch
// and `device()` are unchanged, any (buf, offset) returned by `upload_transient_bytes(kind, ...)`
// remains valid and untouched in GPU memory.
uint64_t transient_ring_epoch(gfx::BufferKind kind);
// Test-only: runs the transient rings' end-of-frame transition on the current device.
void end_transient_ring_frame_for_test();
// Returns a lazily-allocated persistent 16-byte immutable {1, 1, 1, 1} vertex span in
// geometry_pool for the current device, suitable for binding as a stride-0 constant white
// color stream.
bool constant_white_color_buffer(gfx::Buffer*& out_buf, uint32_t& out_offset);
// Uploads (or reuses within the current frame's active vertex ring) a single 16-byte Color
// suitable for binding as a stride-0 constant vertex color stream.
bool upload_transient_constant_color(const Color& color, gfx::Buffer*& out_buf, uint32_t& out_offset);

// Null: the shaders' own states. Not owned; the caller keeps it alive while it is set.
void set_stencil_override(const StencilOverride* override);
// Stencil bits the engine holds for itself (SpriteMask's): a shader's own stencil state (uGUI's Mask) leaves them
// alone, its reference, read and write masks taken out of them. 0: none.
void set_reserved_stencil_bits(uint8_t bits);
// What a pass's pipeline state becomes under the override and the reserved bits (prepare_pass applies it).
void apply_engine_stencil(gfx::PipelineState& st, const StencilOverride* override, uint8_t reserved);
void submit_mesh_draw(Mesh* mesh, int submesh, const Matrix4& world, Material* material,
                      const PropertySheet* override_props, const std::vector<std::string>* extra_keywords = nullptr,
                      const gfx::VertexStream* skinned = nullptr);

// Sets GL view/proj/world matrices directly (used by Screen Space Overlay canvases).
void set_render_matrices(const Matrix4& view, const Matrix4& proj, const Matrix4& world);
void get_render_matrices(Matrix4& view, Matrix4& proj, Matrix4& world);

// Optional render-probe callbacks (RADICAL_RENDER_PROBE, render/probe.cpp in radical_probes).
// Hosts linked with radical_probes register them; Vita game builds and unit tests leave them null.
struct RenderProbeHooks {
    void (*before_cameras)(const std::vector<Camera*>& cameras) = nullptr;
    void (*after_cameras)(const std::vector<Camera*>& cameras, const CameraHooks& hooks) = nullptr;
};
void set_render_probe_hooks(const RenderProbeHooks& hooks);

// Implemented in render/probe.cpp (radical_probes).
void probe_before_cameras(const std::vector<Camera*>& cameras);
void probe_after_cameras(const std::vector<Camera*>& cameras, const CameraHooks& hooks);

}  // namespace radical::render

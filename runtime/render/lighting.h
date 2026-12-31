// Unity's built-in forward lighting: the Light component, the scene's RenderSettings (ambient), and which lights
// light each renderer, as the built-in render pipeline's forward path picks them.
//
// Per renderer (its layer against each light's culling mask, its world bounds against each point and spot light's
// range), Unity sorts the lights that reach it and splits them:
//   - the brightest directional light that isn't NotImportant is the base pass's light (ForwardBase);
//   - Important lights are always per-pixel, then Auto lights in order of brightness until there are
//     QualitySettings.pixelLightCount per-pixel lights; each per-pixel light but the base pass's draws one additive
//     ForwardAdd pass;
//   - of the rest, up to four point lights are per-vertex (VERTEXLIGHT_ON, unity_4LightPos*), and everything else is
//     folded into the ambient spherical harmonics (unity_SH*), with RenderSettings' ambient.
// A LightBlock holds what one pass reads: the base pass's (per renderer) or one per-pixel light's (per light).
// The renderer finds the renderer it draws through set_light_target; nothing here runs for a material without a
// ForwardBase pass.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "core/object.h"
#include "render/matrix.h"
#include "gfx/device.h"

namespace radical::render {

class Texture;
class Material;
class Renderer;
class SpriteRenderer;

// Also the managed LightBakingOutput layout in Unity 2020 and Unity 6.
struct LightBakingOutput {
    enum BakeType : int32_t { Mixed = 1, Baked = 2, Realtime = 4 };
    int32_t probe_index = -1;
    int32_t mask_channel = -1;
    int32_t bake_type = Realtime;
    int32_t mixed_mode = 2;
    bool is_baked = false;
};
static_assert(sizeof(LightBakingOutput) == 20);

class Light final : public Behaviour {
public:
    Light();
    ~Light() override;
    void on_retire() override;
    enum Type : int32_t { Spot = 0, Directional = 1, Point = 2, Rectangle = 3, Disc = 4 };
    enum RenderMode : int32_t { Auto = 0, ForcePixel = 1, ForceVertex = 2 };
    int32_t type = Point;
    Color color{1, 1, 1, 1};
    float intensity = 1.0f;
    float range = 10.0f;
    float spot_angle = 30.0f;
    float inner_spot_angle = 21.80208f;
    float cookie_size = 10.0f;
    float cookie_size_y = 0.0f;  // <= 0 mirrors cookie_size (square); > 0 overrides Y for Unity 6 m_CookieSize2D
    float bounce_intensity = 1.0f;
    float color_temperature = 6570.0f;
    bool use_color_temperature = false;
    LightBakingOutput baking;
    int32_t render_mode = Auto;
    uint32_t culling_mask = 0xffffffffu;
    uint32_t rendering_layer_mask = 1;
    int32_t shadows = 0;  // LightShadows: 0 None, 1 Hard, 2 Soft
    int32_t shadow_resolution = -1;  // LightShadowResolution: -1 FromQualitySettings, 0 Low .. 3 VeryHigh
    int32_t shadow_custom_resolution = -1;  // <= 0 uses shadow_resolution
    float shadow_strength = 1.0f;
    float shadow_bias = 0.05f;
    float shadow_normal_bias = 0.4f;
    float shadow_near_plane = 0.2f;
    int32_t cookie_id = 0;  // the cookie texture's instance id (0: none)
    int32_t active_slot = -1;  // slot in ActiveLightTable (-1 when inactive/disabled)
    Texture* cookie() const;
    float effective_cookie_size_y() const { return cookie_size_y > 0.0f ? cookie_size_y : cookie_size; }
};

// A scene's RenderSettings (class 104). The active scene's is the one drawn with.
class RenderSettings final : public Object {
public:
    RenderSettings();
    ~RenderSettings() override;
    void on_retire() override;
    std::string file;  // the serialized file it came from ("level3"); empty when made at run time
    int32_t ambient_mode = 0;  // AmbientMode: 0 Skybox, 1 Trilight, 3 Flat, 4 Custom
    Color ambient_sky{0.212f, 0.227f, 0.259f, 1};
    Color ambient_equator{0.114f, 0.125f, 0.133f, 1};
    Color ambient_ground{0.047f, 0.043f, 0.035f, 1};
    float ambient_intensity = 1.0f;
    float ambient_probe[27] = {};  // m_AmbientProbe: SphericalHarmonicsL2, 9 per channel
    bool fog = false;
    int32_t fog_mode = 3;
    Color fog_color{0.5f, 0.5f, 0.5f, 1};
    float fog_density = 0.01f;
    float fog_start = 0.0f;
    float fog_end = 300.0f;
    int32_t skybox_id = 0;
    Material* skybox() const;
    int32_t spot_cookie_id = 0;
    int32_t default_spot_cookie_id = 0;  // Unity's built-in "Soft" spot cookie (analytic cone matches it)
    void changed();  // after a script changes the ambient
};

// The RenderSettings drawn with: the active scene's, else the last one loaded, else defaults.
RenderSettings& active_render_settings();

// Per-frame scene ambient colors (UnityPerFrame: unity_AmbientSky, unity_AmbientEquator, unity_AmbientGround,
// glstate_lightmodel_ambient), populated for all passes regardless of LightMode.
struct FrameAmbient {
    uint64_t version = 0;  // monotonic, non-zero once initialized; bumps only when ambient colors change
    float sky[4] = {};
    float equator[4] = {};
    float ground[4] = {};
    float lightmodel[4] = {};
};
const FrameAmbient& frame_ambient();

// QualitySettings.pixelLightCount (the current quality level's until a script sets it).
int32_t pixel_light_count();
void set_pixel_light_count(int32_t n);

// What one pass reads of Unity's light uniforms. `version` changes whenever the values do, so cached constant
// buffers are rewritten only then.
struct LightBlock {
    uint64_t version = 0;
    float light_pos[4] = {0, 0, 1, 0};  // _WorldSpaceLightPos0: direction to the light (w 0) or its position (w 1)
    float light_color[4] = {};          // _LightColor0
    float world_to_light[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};  // unity_WorldToLight, column-major
    float pos_x[4] = {}, pos_y[4] = {}, pos_z[4] = {};  // unity_4LightPosX0/Y0/Z0
    float atten4[4] = {1, 1, 1, 1};                     // unity_4LightAtten0
    float vertex_colors[8][4] = {};                     // unity_LightColor
    float sh[7][4] = {};                                // unity_SHAr, Ag, Ab, Br, Bg, Bb, C
    float ambient_sky[4] = {}, ambient_equator[4] = {}, ambient_ground[4] = {};  // unity_Ambient*
    float lightmodel_ambient[4] = {};                                            // glstate_lightmodel_ambient
    float occlusion_mask_selector[4] = {1, 0, 0, 0};                             // unity_OcclusionMaskSelector
    mutable gfx::Texture* tex0 = nullptr;  // _LightTexture0: attenuation (point) or cookie (spot/directional/point)
    mutable uint64_t tex0_alloc_id = 0;    // gfx::Texture::alloc_id matching tex0 (0 when null)
    mutable int32_t pending_cookie = 0;
    mutable int32_t cookie_id = 0;         // Texture instance_id when tex0 came from a cookie
    bool directional_cookie = false;
    gfx::Texture* texture0(const gfx::Program* program, int slot) const {
        if ((pending_cookie || cookie_id) && (!program || program->reads_texture_slot(slot))) resolve_cookie();
        return tex0;
    }
    void resolve_cookie() const;
    mutable gfx::Sampler sampler0;
    gfx::Texture* tex_b0 = nullptr;  // _LightTextureB0: attenuation for lights with cookies
    gfx::Sampler sampler_b0;
#ifndef __vita__
    bool point_cookie = false;
    Matrix4 spot_projection{};  // Full XYZW projection for spot shaders using _LightTextureB0.
    gfx::Texture* shadow_depth = nullptr;
    uint32_t spot_shadow_mask = 0;  // Light::rendering_layer_mask of the forward shadow map
    Matrix4 world_to_shadow{};
    float shadow_data[4]{};
    float light_projection[4]{};
    float inverse_range = 0.0f;  // _LightPositionRange.w
#endif
};

// A pass's LightMode, as the camera draws it.
enum class LightMode : int8_t { Unlit, ForwardBase, ForwardAdd, PrePassBase, PrePassFinal, NotDrawn };
struct ShaderPass;
LightMode light_mode_of(const ShaderPass& pass);

// The keyword a ForwardAdd pass is drawn with for one light. SpotCookie selects Unity's SPOT variant while
// instructing built-in Cg ForwardAdd shaders to sample _LightTexture0 instead of the analytic default spot cone.
enum class AddKind : uint8_t {
    Directional,
    DirectionalCookie,
    Point,
    Spot,
    SpotCookie,
    SpotShadow,
    PointShadow,
    PointCookie,
    PointCookieShadow,
    Count,
};
#ifndef __vita__
struct ForwardShadowLight {
    const Light* light;
    Matrix4 view;
    LightBlock* block;
};
void forward_shadow_lights(uint32_t camera_mask, std::vector<ForwardShadowLight>& out);
#endif
const char* add_kind_keyword(AddKind k);

// The lights one renderer is drawn with.
struct ObjectLights {
    const LightBlock* base = nullptr;  // the ForwardBase pass's
    bool vertex_lights = false;        // the base pass needs VERTEXLIGHT_ON
    bool has_demoted_local = false;    // true if any Point/Spot light was folded into vertex/SH instead of ForwardAdd
    uint32_t add_count = 0;            // ForwardAdd passes, one per further per-pixel light
    const LightBlock* const* add = nullptr;
    const AddKind* add_kind = nullptr;
    const uint32_t* add_light_index = nullptr;  // index into the camera's active light list (for scissor lookup)
};

// The renderer the next draws are for (Unity lights each renderer by its layer and world bounds). Set by the scene
// drawing loops around each renderer; nullptr: no renderer (ambient only, no lights).
struct LightTarget {
    const Renderer* renderer = nullptr;  // bounds and layer from it, computed only if a lit pass is drawn
    int32_t layer = 0;                   // when renderer is null
    // When renderer is null: the world bounds, asked for only if a point or spot light could reach it (null: none,
    // only directional lights light it).
    void (*bounds)(const void* ctx, Vector3& center, Vector3& extents) = nullptr;
    const void* ctx = nullptr;
    bool receive_shadows = true;  // Graphics.DrawMesh
    int casting = 0;              // nonzero only while submitting geometry to the shadow map
};
void set_light_target(const LightTarget* t);
const LightTarget* light_target();
struct ScopedLightTarget {
    explicit ScopedLightTarget(const LightTarget* t) : saved_(light_target()) { set_light_target(t); }
    ~ScopedLightTarget() { set_light_target(saved_); }
    ScopedLightTarget(const ScopedLightTarget&) = delete;
    ScopedLightTarget& operator=(const ScopedLightTarget&) = delete;

private:
    const LightTarget* saved_;
};

// Single-pass multi-light ForwardBase packing mode (RADICAL_SPRITE_ONEPASS_LIGHTS).
enum class OnePassLightMode : uint8_t {
    Off,     // Standard Unity multi-pass ForwardBase + ForwardAdd
    Enabled, // Fold up to 4 lights on small sprites (and wide room-spanning point lights on large quads)
             // into ForwardBase VERTEXLIGHT_ON (8i FS) + SH overflow, keeping localized floor/wall pools
             // in scissored analytic ForwardAdd
};

// The current target's lights, for the camera being drawn (render::current_camera()). Valid until the next call.
const ObjectLights& object_lights(OnePassLightMode onepass = OnePassLightMode::Off);
// Populates `out` with the canonical sorted list of active non-ForceVertex, cookie-less Point/Spot lights on
// `layer`'s bitmask when it is safe to share a single constant-Z light grid across sprites on that layer
// (`!ol.vertex_lights && !ol.has_demoted_local`, count <= 32, and every light in `ol.add` is included).
// Returns false when the sprite must use its exact `ol.add` list.
bool layer_shared_grid_lights(const ObjectLights& ol, ObjectLights& out);
// Viewport- and plane-Z-culled variant for orthographic constant-Z sprite light grids. Excludes lights whose
// world AABB cannot reach the lattice-aligned viewport at `plane_z` or that lie behind/coplanar with `plane_z`
// (where SpriteLightGrid::compute evaluates zero contribution), and optionally writes a value-based 64-bit
// content hash of the shared light set.
bool layer_shared_grid_lights(const ObjectLights& ol, const Matrix4& cam_vp, const gfx::Viewport& vp,
                              float plane_z, int step, ObjectLights& out, uint64_t* out_sig_hash = nullptr);
// Legacy deferred lights are per pixel regardless of the forward pixel-light budget. The final
// shader gets ambient only, so light already in the buffer cannot also be folded into its SH.
struct PrepassLight {
    Vector4 source;  // direction to light (w = 0) or position (w = inverse range squared)
    Vector4 color;   // RGB irradiance, W shadow strength for this receiver
    Vector4 cone;    // spot: axis and cotangent (> 0); point shadow: (slot, 0, 0, 0); otherwise 0
};
struct PointShadowCandidate {
    const Light* light = nullptr;
    Vector3 pos{};
    float range = 0;
    float luminance = 0;
};
const Light* prepass_shadow_light(uint32_t camera_mask, Light::Type type, Matrix4& world_to_light);
void prepass_point_shadow_lights(uint32_t camera_mask, std::vector<PointShadowCandidate>& out);
// Active lights affecting the current target in Legacy Deferred. When `lights` is null, skips filling
// the per-light list (for single-pass PrePassFinal shaders that do not read _LightBuffer).
const LightBlock* prepass_lights(std::vector<PrepassLight>* lights, const Light* sun, const Light* spot,
                                 const Light* const* points = nullptr, int point_count = 0,
                                 bool include_main_directional = false);
// Zero-copy variant: when `want_lights` is true, sets `*out_lights` to a borrowed vector valid until the next call.
// If `out_lights_ver` is non-null, writes a monotonic version (non-zero when borrowed from cache) that only bumps when
// the borrowed lights list is rebuilt.
const LightBlock* prepass_lights_view(const std::vector<PrepassLight>*& out_lights, bool want_lights,
                                      const Light* sun, const Light* spot,
                                      const Light* const* points = nullptr, int point_count = 0,
                                      bool include_main_directional = false, uint64_t* out_lights_ver = nullptr);
uint64_t prepass_light_signature(int layer, uint32_t rendering_layer_mask, bool receive_shadows,
                                 const Light* sun, const Light* spot,
                                 const Light* const* points = nullptr, int point_count = 0);
// Number of times object_lights() reused validated SpriteRenderer::CullCache bounds (for unit tests).
uint64_t sprite_bounds_cache_hits_for_test();
// Test inspection hooks for ActiveLightTable and decoupled per-light dirty tracking.
size_t active_light_count_for_test();
uint64_t lighting_global_epoch_for_test();
uint64_t object_lights_cache_hits_for_test();

// A Light or the RenderSettings changed in a way the frame's light list must see at once (scripts' setters).
void note_light_changed();
void note_light_changed(Light* l);
// Called from player::set_behaviour_enabled() so ActiveLightTable tracks Light::enabled in O(1).
void light_enabled_changed(Behaviour* b);
// A camera render starts: the scene's lights are gathered again on first use (they may have moved or been turned
// off since the last render, Camera.Render included).
void begin_camera_lighting();
// Whether drawing a ForwardBase pass lit can change anything for a program reading `reads` (ProgramVariant::
// light_reads): a light is active for this camera, or the program reads the ambient SH (bit 2) and it is non-zero.
// Per-frame ambient colors (unity_Ambient*, glstate_lightmodel_ambient) are always bound via Builtins for all passes.
// When lighting doesn't matter, the pass is drawn as an unlit one and batches as one.
bool lighting_matters(uint8_t reads);
// True when any active non-directional (Point or Spot) light for this camera includes `layer` in its culling mask.
bool layer_has_local_lights(int layer);
// True when any active directional light on `layer` can emit a ForwardAdd pass (e.g. directional cookie or
// multiple directional lights on the same layer).
bool layer_has_directional_add_lights(int layer);
// True when any active Point/Spot light matching `layer` and `rendering_layer_mask` overlaps `[center-extents, center+extents]`.
bool bounds_hit_local_light(int layer, uint32_t rendering_layer_mask, const Vector3& center, const Vector3& extents);

// Screen-space scissor result for a ForwardAdd light pass (in device window coordinates, origin top-left).
enum class LightScissorKind : uint8_t {
    Full,     // Full active viewport (directional light, camera inside/near volume, or degenerate projection)
    Clipped,  // Strict non-empty subset of the active viewport
    Empty,    // Wholly outside the active viewport (skip the ForwardAdd draw)
};
struct LightScissorResult {
    LightScissorKind kind = LightScissorKind::Full;
    gfx::Viewport rect{};
};

// Env toggle for ForwardAdd screen-space light scissor rects (RADICAL_LIGHT_SCISSOR, default on).
bool light_scissor_enabled();

// Experimental on GXM (RADICAL_SPRITE_SPOT_SCISSOR=1). The PC's own DXBC has no Cg coverage guarantee.
bool sprite_spot_scissor_enabled();
void set_sprite_spot_scissor_for_test(int mode);

// An orthographic view of a constant-Z sprite, clipped to the viewport. The visible world rectangle maps
// from lo to hi in device order (left to right, top to bottom), including render-to-texture Y inversion.
struct SpriteSpotPlane {
    Vector3 lo, hi;
    float magnitude[2];  // upper bounds on absolute X/Y terms before cancellation and viewport clipping
    gfx::Viewport visible;

    // Both rectangles have already been clipped and validated by sprite_spot_plane.
    bool covers_eighth(const gfx::Viewport& view) const {
        return int64_t(8) * visible.width * visible.height >= int64_t(view.width) * view.height;
    }
};
enum class SpritePlaneLimit : unsigned { QuadGrid = 4, Scissor = 32, Grid = 128, ComplexGrid = 1024 };
bool sprite_spot_plane(const SpriteRenderer& sr, const Matrix4& world, const Matrix4& vp,
                       const gfx::Viewport& viewport, int target_w, int target_h, SpriteSpotPlane& out,
                       SpritePlaneLimit limit = SpritePlaneLimit::Scissor);

// One additive pass interpolates the sum of the lights at these screen-space nodes.
// The base sprite texture, tint and geometry still use the original pixel resolution.
struct SpriteLightGrid {
    int x = 0, y = 0, w = 0, h = 0, step = 0;
    uint64_t content_version = 0;
    std::vector<uint8_t> bytes;
    bool compute(const SpriteSpotPlane&, const Matrix4&, const gfx::Viewport&, const ObjectLights&, int spacing);

    // Maps orthographic clip-space XY (c.w == 1) directly to grid texture UV, matching GXM's
    // viewport transform pixel.xy = (c.x * hw + vp.x + hw, -c.y * hh + vp.y + hh) without WPOS.
    void clip_st(const gfx::Viewport& vp, float out[4]) const {
        const float hw = float(vp.width) * 0.5f;
        const float hh = float(vp.height) * 0.5f;
        const float sx = 1.f / (w * step);
        const float sy = 1.f / (h * step);
        const float tx = (.5f - float(x) / step) / w;
        const float ty = (.5f - float(y) / step) / h;
        out[0] = hw * sx;
        out[1] = -hh * sy;
        out[2] = (float(vp.x) + hw) * sx + tx;
        out[3] = (float(vp.y) + hh) * sy + ty;
    }
};

// Conservative inclusive integer cell bounds [col0..col1] x [row0..row1] for one point or spot light
// on a w x h grid whose cell (k, j) sits at world position origin + du * k + dv * j.
// Returns false when no grid cell can receive non-zero illumination (col0 > col1 || row0 > row1).
// Falls back conservatively to [0..w-1] x [0..h-1] for degenerate/zero-length basis or non-finite inputs.
struct LightGridBounds {
    int col0 = 0, col1 = -1;
    int row0 = 0, row1 = -1;
};
bool light_grid_cell_bounds(const Vector3& origin, const Vector3& du, const Vector3& dv, int w, int h,
                            const float world_to_light[16], bool spot, LightGridBounds& out);
// Full keeps the original pass. Empty means no RGB contribution (the pass can still contribute alpha).
// When alpha needs replay, wider clips require a dedicated, ready-to-draw alpha program.
struct SpriteSpotScissor {
    LightScissorKind kind = LightScissorKind::Full;
    gfx::Viewport rect{};
    bool requires_alpha_program = false;
};
// An optional ForwardAdd volume is already clipped to the active device viewport.
SpriteSpotScissor sprite_spot_scissor(const SpriteSpotPlane& plane, const LightBlock& light,
                                       const gfx::Viewport* volume = nullptr, bool opaque = false);

// Env toggle for single-pass multi-light sprite ForwardBase + lit sprite batching
// (RADICAL_SPRITE_ONEPASS_LIGHTS, default on on PS Vita, off on PC).
bool sprite_onepass_lights_enabled();
void set_sprite_onepass_lights_for_test(int mode);

// Cached screen-space scissor rect for one ForwardAdd light (`light_index` from ObjectLights::add_light_index).
LightScissorResult forward_add_light_scissor(uint32_t light_index, const Matrix4& view, const Matrix4& proj_gpu,
                                             const Matrix4& vp, const gfx::Viewport& viewport, int target_w,
                                             int target_h, uint64_t gl_ver);

// --- pure helpers (unit-tested) ---------------------------------------------------------------------------------

// Conservative spot-light illuminated volume vs AABB test (zero false negatives).
// `right`, `up`, `fwd` form the spot light's orthonormal world basis (`fwd` is its +Z cone axis).
bool spot_cone_intersects_aabb(const Vector3& apex, const Vector3& right, const Vector3& up, const Vector3& fwd,
                               float range, float spot_angle_deg, bool square_cookie, const Vector3& box_center,
                               const Vector3& box_extents);

// Conservative screen-space scissor rect for a point light's sphere (world_pos, range) in device window coords.
LightScissorResult project_point_light_scissor(const Vector3& world_pos, float range, const Matrix4& view,
                                               const Matrix4& proj_gpu, const gfx::Viewport& viewport, int target_w,
                                               int target_h);

// Conservative screen-space scissor rect for a spot light's illuminated volume in device window coords.
LightScissorResult project_spot_light_scissor(const Vector3& apex, const Vector3& right, const Vector3& up,
                                              const Vector3& fwd, float range, float spot_angle_deg,
                                              const Matrix4& vp, const gfx::Viewport& viewport, int target_w,
                                              int target_h);

// Unity's point-light falloff for a squared distance over range squared: 1 / (1 + 25 d2), faded to 0 from 0.8 to 1.
float light_attenuation(float dist2_norm);

// True when a wide point light can safely fold into ForwardBase VERTEXLIGHT_ON on an AABB (the box fits well
// inside the light's range so per-vertex Gouraud interpolation does not drop to black at the corners).
bool can_fold_wide_point_light(const Vector3& light_pos, float range, const Vector3& box_center,
                               const Vector3& box_extents);

// Analytic soft spot-cone cookie attenuation [0, 1] at world point `p` (matching Unity's Soft spot cookie).
float spot_cookie_at(const Vector3& apex, const Vector3& right, const Vector3& up, const Vector3& fwd,
                     float spot_angle_deg, const Vector3& p);

// Spherical harmonics as ShadeSH9 evaluates them, per channel (linear colour):
//   E(n) = c[0] + c[1] x + c[2] y + c[3] z + c[4] xy + c[5] yz + c[6] z^2 + c[7] zx + c[8] (x^2 - y^2),
// which is unity_SHA* (x, y, z, constant), unity_SHB* (xy, yz, zz, zx) and unity_SHC (x^2 - y^2).
struct SHPoly {
    float c[3][9] = {};
    void add_ambient(const float rgb[3]);
    // A light from unit direction `d` (towards the light) of colour `rgb`: Unity's SH light, the clamped cosine lobe
    // to order 2, scaled so its peak is `rgb` (16/17 of the plain projection).
    void add_directional(const Vector3& d, const float rgb[3]);
    // Unity's SphericalHarmonicsL2 (9 coefficients per channel, Unity's order) as an ambient probe.
    void add_unity_probe(const float sh[27]);
    // A gradient ambient: sky above, equator at the horizon, ground below.
    void add_trilight(const float sky[3], const float equator[3], const float ground[3]);
    void to_shader(float out[7][4]) const;  // unity_SHAr, SHAg, SHAb, SHBr, SHBg, SHBb, SHC
    float eval(int channel, const Vector3& n) const;
};

// Returns the packed spotlight matrix used for CPU grids and analytic Cg shaders.
// The optional full projection has the same cookie UVs and preserves squared
// distance in dot(lightCoord.xyz, lightCoord.xyz) for the range lookup.
Matrix4 spot_world_to_light(const Matrix4& light_world_to_local, float range, float spot_angle_deg,
                            Matrix4* projected = nullptr);

// Orthographic unity_WorldToLight for a directional light cookie: maps light-local XY to
// cookie UVs centered at (0.5, 0.5) with width `cookie_size_x` and height `cookie_size_y`
// (<= 0 mirrors `cookie_size_x`; non-positive or non-finite falls back to Unity's default 10.0),
// leaving UVs invariant along light-local +Z.
Matrix4 directional_world_to_light(const Matrix4& light_world_to_local, float cookie_size_x,
                                   float cookie_size_y = 0.0f);

// Unity's forward light assignment for one renderer, on candidates already known to reach it.
struct LightCandidate {
    int32_t type = Light::Point;
    int32_t render_mode = Light::Auto;
    float importance = 0.0f;  // brightness at the renderer
    uint32_t index = 0;       // the caller's
    bool has_cookie = false;  // directional lights with cookies cannot use ForwardBase
};
struct LightAssignment {
    int32_t main = -1;                  // candidate index of the base pass's directional light, or -1
    std::vector<uint32_t> pixel;        // further per-pixel lights (one ForwardAdd pass each), in draw order
    std::vector<uint32_t> vertex;       // up to four point lights, per vertex
    std::vector<uint32_t> sh;           // the rest, into the spherical harmonics
};
// At most kMaxAddPasses further per-pixel lights per renderer (Unity has no limit for Important lights): the
// brightest at the renderer keep their pass, the rest become vertex or SH lights. It bounds the passes one draw can
// take; it is above what games light one renderer with (Mother Russia Bleeds: 25 in a club scene, where folding all
// but 8 into SH/vertex lights visibly washes the light pools out).
constexpr uint32_t kMaxAddPasses = 32;
void assign_lights(const LightCandidate* c, size_t n, int32_t pixel_light_count, LightAssignment& out,
                   uint32_t max_add = kMaxAddPasses);

Component* clone_light(const Component* src);

}  // namespace radical::render

namespace radical {
RADICAL_OBJECT_CAST_CLASS_ID(render::Light, ClassID::Light);
RADICAL_OBJECT_CAST_CLASS_ID(render::RenderSettings, ClassID::RenderSettings);
}  // namespace radical

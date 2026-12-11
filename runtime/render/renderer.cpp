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
#include "core/log.h"
#include "core/platform.h"
#include "core/profile.h"
#include "core/sha256.h"
#include "player/player.h"
#include "player/report.h"
#include "player/timing.h"
#include "render/formats.h"
#include "render/geometry_pool.h"
#include "render/image.h"
#include "render/lighting.h"
#include "render/material.h"
#include "render/ring_space.h"
#include "render/sprite.h"
#include "render/texture_pack.h"
#include "render/ui.h"
#include "scripting/icalls.h"

#ifdef __vita__
#include "gfx/gxm/gxm.h"
#endif

namespace radical::render {

namespace {

// --- state ---------------------------------------------------------------------------------

struct MatrixState {
    Matrix4 view = Matrix4::identity();
    Matrix4 proj = Matrix4::identity();  // GL-style
    Matrix4 world = Matrix4::identity();
};

MatrixState g_gl;
uint64_t g_gl_ver = 1;
Rect g_pixel_viewport{0, 0, 0, 0};  // the last set_pixel_viewport
std::vector<MatrixState> g_gl_stack;
RenderTexture* g_active = nullptr;
Camera* g_current = nullptr;
int g_frame = 0;
bool g_target_is_texture = false;
RenderTexture* g_target_rt = nullptr;  // the device's colour target now; null: the back buffer
int g_target_w = 0, g_target_h = 0;
RenderProbeHooks g_render_probe_hooks;

inline void touch_gl() { ++g_gl_ver; }

std::string shot_out_dir() {
    const char* env = std::getenv("RADICAL_RENDER_PROBE_DIR");
    std::string d = env ? env : "../render";
    platform::make_dir(d);
    return d + "/";
}

bool g_render_shot_failed = false;

bool save_png_of(const std::string& path, RenderTexture* rt, int w, int h);

void save_render_shot(const char* file, RenderTexture* rt, int w, int h) {
    std::string path = shot_out_dir() + file;
    bool ok = save_png_of(path, rt, w, h);
    if (!ok) g_render_shot_failed = true;
    std::string line = std::string(ok ? "PASS " : "FAIL ") + "render: wrote " + path + " (" + std::to_string(w) + "x" +
                       std::to_string(h) + ")";
    if (ok) RLOG("render-probe", "%s", line.c_str());
    else RERROR("render-probe", "%s", line.c_str());
    report::note_probe(line);
}

// The target (the back buffer for null) as a PNG at `path`. False if it couldn't be read or written.
bool save_png_of(const std::string& path, RenderTexture* rt, int w, int h) {
    std::vector<uint8_t> rgba;
    if (!read_back(rt, 0, 0, w, h, rgba)) return false;
    // Rows come bottom first; PNG wants top first.
    std::vector<uint8_t> flipped(rgba.size());
    size_t row = size_t(w) * 4;
    for (int y = 0; y < h; y++) std::memcpy(&flipped[size_t(y) * row], &rgba[size_t(h - 1 - y) * row], row);
    // The presented back buffer has no transparency on screen: force opaque alpha so cameras that
    // clear to (0, 0, 0, 0) do not appear white in PNG viewers when no post-process overwrites alpha.
    if (!rt) {
        for (size_t i = 3; i < flipped.size(); i += 4) flipped[i] = 255;
    }
    return image::write_png(path, flipped.data(), w, h);
}

// ScreenCapture.CaptureScreenshot's requests: written after this frame's cameras, as Unity writes them at the end of
// the frame.
std::vector<std::string> g_screenshot_requests;

void write_requested_screenshots() {
    if (g_screenshot_requests.empty()) return;
    std::vector<std::string> paths;
    paths.swap(g_screenshot_requests);
    if (!device()) {
        RWARN("screenshot", "no GPU device: %zu ScreenCapture.CaptureScreenshot request(s) dropped", paths.size());
        return;
    }
    profile::Excluded tooling;
    int bw = 0, bh = 0;
    device()->backbuffer_size(bw, bh);
    for (const std::string& path : paths) {
        if (save_png_of(path, nullptr, bw, bh)) RLOG("screenshot", "wrote %s (%dx%d)", path.c_str(), bw, bh);
        else RWARN("screenshot", "couldn't write %s", path.c_str());
    }
}

// RADICAL_RENDER_SHOT=n,m,...: saves the back buffer after the cameras of those frames, as
// shot-<frame>-backbuffer.png, and each camera's target texture, as shot-<frame>-rt-<camera>.png
// (the camera's GameObject name, with anything but letters, digits, '-' and '_' as '_'; a target
// two cameras share is saved once, under the first one's name).
void capture_render_shots(const std::vector<Camera*>& cameras) {
    static std::vector<int> frames;
    static bool parsed = false;
    if (!parsed) {
        parsed = true;
        if (const char* e = std::getenv("RADICAL_RENDER_SHOT"))
            for (const char* p = e; *p;) {
                frames.push_back(std::atoi(p));
                while (*p && *p != ',') p++;
                if (*p == ',') p++;
            }
    }
    int f = frame_number();
    if (frames.empty() || std::find(frames.begin(), frames.end(), f) == frames.end()) return;
    if (!device()) {
        g_render_shot_failed = true;
        std::string line = "FAIL render: RADICAL_RENDER_SHOT frame " + std::to_string(f) + " skipped: no GPU device";
        RERROR("render-probe", "%s", line.c_str());
        report::note_probe(line);
        return;
    }
    // Reading back and encoding the PNGs is test tooling, not the frame's work: left out of every per-frame figure.
    profile::Excluded tooling;
    int bw = 0, bh = 0;
    device()->backbuffer_size(bw, bh);
    std::string base = "shot-" + std::to_string(f);
    save_render_shot((base + "-backbuffer.png").c_str(), nullptr, bw, bh);
    std::vector<RenderTexture*> saved;
    for (Camera* cam : cameras) {
        auto* rt = cam && cam->target_texture && !cam->target_texture->is_destroyed()
                       ? dynamic_cast<RenderTexture*>(cam->target_texture)
                       : nullptr;
        if (!rt || std::find(saved.begin(), saved.end(), rt) != saved.end()) continue;
        saved.push_back(rt);
        std::string name = cam->game_object ? cam->game_object->name : std::string();
        if (name.empty()) name = "camera";
        for (char& c : name)
            if (!std::isalnum(uint8_t(c)) && c != '-' && c != '_') c = '_';
        save_render_shot((base + "-rt-" + name + ".png").c_str(), rt, rt->width, rt->height);
    }
}

struct PassSnapshot {
    bool valid = false;
    std::shared_ptr<ShaderData> shader;
    int pass = 0;
    PropertySheet props;
    std::vector<std::string> keywords;
};
PassSnapshot g_pass;

struct QuadVertex {
    float pos[3];
    float uv[2];
};

struct QuadBatchData {
    std::vector<QuadVertex> vertices;
    std::vector<uint16_t> indices;
};

struct StagedQuad {
    QuadPush q;
    uint64_t queue_seq = 0;
};
std::vector<StagedQuad> g_staged_quads;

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
std::vector<Queued> g_queue;
uint64_t g_queue_order = 0;

std::vector<RenderTexture*> g_temporaries;
size_t g_temp_rt_budget_override = 0;
bool g_temp_rt_reclaim_installed = false;

size_t temp_rt_color_bytes(const RenderTexture* rt) {
    if (!rt || !rt->color) return 0;
    const gfx::TextureDesc& d = rt->color->desc;
    if (d.width <= 0 || d.height <= 0) return 0;
    size_t bytes = gfx::image_size(d.format, d.width, d.height);
    if (d.mips > 1) bytes += bytes / 3;
    return bytes;
}

size_t temp_rt_idle_budget() {
    if (g_temp_rt_budget_override > 0) return g_temp_rt_budget_override;
#ifdef __vita__
    // 2.5 MiB holds one full-screen 960x544 RGBA8/RGBX8 post-process target (~1.99 MiB CDRAM) plus
    // a small quarter-res auxiliary target, while keeping steady CDRAM usage tightly bounded.
    constexpr size_t kVitaCdramHeadroomFloor = size_t(6) << 20;
    if (gfx::gxm::free_memory().cdram_for_textures < kVitaCdramHeadroomFloor) return 0;
    return (size_t(5) << 20) / 2u;
#else
    return size_t(16) << 20;
#endif
}

void ensure_temp_rt_reclaim_installed() {
    if (g_temp_rt_reclaim_installed) return;
    g_temp_rt_reclaim_installed = true;
    gfx::set_temp_rt_reclaim_handler([](size_t bytes) { return reclaim_idle_temporaries(bytes); });
}

void trim_temporary_pool() {
    if (!shader_prewarm_postfx_enabled()) {
        for (RenderTexture* rt : g_temporaries)
            if (!rt->temporary_in_use && g_frame - rt->temporary_last_used > 15 && rt->created()) rt->release();
        return;
    }
    const size_t budget = temp_rt_idle_budget();
    // Only count stale (>15 frames unused) temporaries against the idle-retention budget: targets used
    // every frame (e.g. GrabPass or always-on camera image effects) are part of the active working set
    // and must not crowd out a pooled post-process target whose volume weight toggles between 0 and >0.
    size_t total_stale = 0;
    std::vector<RenderTexture*> stale;
    for (RenderTexture* rt : g_temporaries) {
        if (rt->temporary_in_use || !rt->created()) continue;
        if (g_frame - rt->temporary_last_used > 15) {
            const size_t color_bytes = temp_rt_color_bytes(rt);
            if (color_bytes == 0) {
                // Depth-only / shadow temporaries have no color attachment (on Vita they live in LPDDR,
                // where allocation failures do not trigger reclaim); keep age-based eviction for them.
                rt->release();
                continue;
            }
            total_stale += color_bytes;
            stale.push_back(rt);
        }
    }
    if (total_stale <= budget || stale.empty()) return;
    // Evict least-recently-used stale temporaries until retained stale color memory fits within the budget.
    std::stable_sort(stale.begin(), stale.end(), [](const RenderTexture* a, const RenderTexture* b) {
        return a->temporary_last_used < b->temporary_last_used;
    });
    for (RenderTexture* rt : stale) {
        if (total_stale <= budget) break;
        const size_t b = temp_rt_color_bytes(rt);
        rt->release();
        total_stale = (total_stale > b) ? (total_stale - b) : 0;
    }
}

// Property ids of the values the engine fills.
struct Builtins {
    enum Kind : uint8_t {
        None = 0,
        ObjectToWorld, WorldToObject, MatrixVP, MatrixV, MatrixInvV, MatrixP, MatrixMVP, MatrixMV,
        WorldTransformParams, Time, SinTime, CosTime, DeltaTime, ProjectionParams, ScreenParams,
        ZBufferParams, OrthoParams, CameraPos, CameraProjection, CameraInvProjection, ColorSpaceDouble,
    };
    int32_t object_to_world, world_to_object, matrix_vp, matrix_v, matrix_inv_v, matrix_p, matrix_mvp, matrix_mv,
        world_transform_params, time, sin_time, cos_time, delta_time, projection_params, screen_params, zbuffer_params,
        ortho_params, camera_pos, camera_projection, camera_inv_projection, color_space_double, lod_fade, main_tex,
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
        lod_fade = reg("unity_LODFade", None);
        main_tex = reg("_MainTex", None);
    }
    uint8_t kind_of(int32_t id) const {
        return (id >= 0 && size_t(id) < kinds.size()) ? kinds[size_t(id)] : uint8_t(None);
    }
};
const Builtins& builtins() {
    static Builtins b;
    return b;
}

// Unity's light uniforms, which the engine sets for ForwardBase and ForwardAdd passes from the lights that reach the
// object (render/lighting.h). Outside those passes they are ordinary properties.
struct LightIds {
    enum Kind : uint8_t {
        None = 0, LightPos0, LightColor0, WorldToLight, PosX, PosY, PosZ, Atten4, VertexColors,
        SHAr, SHAg, SHAb, SHBr, SHBg, SHBb, SHC, AmbientSky, AmbientEquator, AmbientGround, LightModelAmbient,
    };
    int32_t tex0, tex_b0;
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
        reg("_LightMatrix0", WorldToLight);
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
        reg("unity_AmbientSky", AmbientSky);
        reg("unity_AmbientEquator", AmbientEquator);
        reg("unity_AmbientGround", AmbientGround);
        reg("glstate_lightmodel_ambient", LightModelAmbient);
        tex0 = property_id("_LightTexture0");
        tex_b0 = property_id("_LightTextureB0");
    }
    uint8_t kind_of(int32_t id) const { return (id >= 0 && size_t(id) < kinds.size()) ? kinds[size_t(id)] : uint8_t(None); }
};
const LightIds& light_ids() {
    static LightIds ids;
    return ids;
}

// The light block of the lit pass being drawn (render/lighting.h); null outside ForwardBase/ForwardAdd draws.
const LightBlock* g_lit_block = nullptr;
const LightBlock kNoLights{};

// _LightTexture0 / _LightTextureB0 of the lit pass being drawn, or null for any other texture.
bool light_texture(int32_t prop, const LightBlock& b, gfx::Texture*& tex, gfx::Sampler& smp) {
    const LightIds& ids = light_ids();
    if (prop < 0) return false;
    if (prop == ids.tex0) {
        tex = b.tex0;
        smp = b.sampler0;
        return true;
    }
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
};

const PropValue* lookup(int32_t id, const Props& p) {
    if (p.mpb)
        if (const PropValue* v = p.mpb->find(id)) return v;
    if (p.material)
        if (const PropValue* v = p.material->find(id)) return v;
    return global_properties().find(id);
}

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
    int target_w = 0, target_h = 0;
    const Camera* camera = nullptr;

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

const CamEnv kDefaultCamEnv{};

const CamEnv& current_cam_env() {
    static CamEnv s_cam;
    if (s_cam.gl_ver != g_gl_ver) {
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
    return s_cam;
}

struct DrawEnv {
    Matrix4 world = Matrix4::identity();
    const CamEnv* cam = &kDefaultCamEnv;
    bool into_texture = false;
};

DrawEnv make_env(const Matrix4& world) {
    const CamEnv& cam = current_cam_env();
    return {world, &cam, cam.into_texture};
}

}  // namespace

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
                v.light_reads |= cp.light_kind >= LightIds::AmbientSky ? 8 : cp.light_kind >= LightIds::SHAr ? 2 : 1;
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
        if (tb.prop >= 0 && (tb.prop == light_ids().tex0 || tb.prop == light_ids().tex_b0)) v.light_reads |= 4;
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

inline void write_fast_vec(const CBParam& cp, const float v[4], uint8_t* buf, size_t size) {
    uint8_t* dst = buf + cp.offset;
    switch (cp.fast_pack) {
        case kPackFloat1: std::memcpy(dst, v, 4); return;
        case kPackVec2: std::memcpy(dst, v, 8); return;
        case kPackVec3: std::memcpy(dst, v, 12); return;
        case kPackVec4: std::memcpy(dst, v, 16); return;
        default: {
            float tmp[16] = {v[0], v[1], v[2], v[3]};
            pack_param(cp, tmp, 1, dst, size - size_t(cp.offset));
            return;
        }
    }
}

inline void write_fast_mat(const CBParam& cp, const float m[16], uint8_t* buf, size_t size) {
    uint8_t* dst = buf + cp.offset;
    if (cp.fast_pack == kPackMat4Col) {
        std::memcpy(dst, m, 64);
        return;
    }
    if (cp.fast_pack == kPackMat4Row) {
        const float t[16] = {
            m[0], m[4], m[8],  m[12],
            m[1], m[5], m[9],  m[13],
            m[2], m[6], m[10], m[14],
            m[3], m[7], m[11], m[15],
        };
        std::memcpy(dst, t, 64);
        return;
    }
    pack_param(cp, m, 1, dst, size - size_t(cp.offset));
}

inline bool write_builtin_param(uint8_t kind, const CBParam& cp, const Matrix4& world, const CamEnv& cam,
                                uint8_t* buf, size_t size, bool world_is_identity = false) {
    if (kind == Builtins::None) return false;
    if (cp.offset < 0 || size_t(cp.offset) >= size) return true;
    switch (kind) {
        case Builtins::ObjectToWorld: write_fast_mat(cp, world.m, buf, size); return true;
        case Builtins::WorldToObject: {
            if (world_is_identity) {
                write_fast_mat(cp, world.m, buf, size);
            } else {
                const Matrix4 inv = world.inverse();
                write_fast_mat(cp, inv.m, buf, size);
            }
            return true;
        }
        case Builtins::MatrixVP: write_fast_mat(cp, cam.vp.m, buf, size); return true;
        case Builtins::MatrixV: write_fast_mat(cp, cam.view.m, buf, size); return true;
        case Builtins::MatrixInvV: write_fast_mat(cp, cam.view_inverse().m, buf, size); return true;
        case Builtins::MatrixP: write_fast_mat(cp, cam.proj_gpu.m, buf, size); return true;
        case Builtins::MatrixMVP: {
            if (world_is_identity) {
                write_fast_mat(cp, cam.vp.m, buf, size);
            } else {
                const Matrix4 mvp = cam.vp * world;
                write_fast_mat(cp, mvp.m, buf, size);
            }
            return true;
        }
        case Builtins::MatrixMV: {
            if (world_is_identity) {
                write_fast_mat(cp, cam.view.m, buf, size);
            } else {
                const Matrix4 mv = cam.view * world;
                write_fast_mat(cp, mv.m, buf, size);
            }
            return true;
        }
        case Builtins::CameraProjection: write_fast_mat(cp, cam.proj_gl.m, buf, size); return true;
        case Builtins::CameraInvProjection: write_fast_mat(cp, cam.proj_gl_inverse().m, buf, size); return true;
        case Builtins::WorldTransformParams: {
            const float v[4] = {0.0f, 0.0f, 0.0f, 1.0f};
            write_fast_vec(cp, v, buf, size);
            return true;
        }
        case Builtins::Time: {
            const float t = shader_time();
            const float v[4] = {t / 20.0f, t, t * 2.0f, t * 3.0f};
            write_fast_vec(cp, v, buf, size);
            return true;
        }
        case Builtins::SinTime: {
            const float t = shader_time();
            const float v[4] = {std::sin(t / 8.0f), std::sin(t / 4.0f), std::sin(t / 2.0f), std::sin(t)};
            write_fast_vec(cp, v, buf, size);
            return true;
        }
        case Builtins::CosTime: {
            const float t = shader_time();
            const float v[4] = {std::cos(t / 8.0f), std::cos(t / 4.0f), std::cos(t / 2.0f), std::cos(t)};
            write_fast_vec(cp, v, buf, size);
            return true;
        }
        case Builtins::DeltaTime: {
            const float dt = player::state.delta_time;
            const float inv = dt > 0.0f ? 1.0f / dt : 0.0f;
            const float v[4] = {dt, inv, dt, inv};
            write_fast_vec(cp, v, buf, size);
            return true;
        }
        case Builtins::ProjectionParams: {
            const float n = cam.camera ? cam.camera->near_clip : 0.3f;
            const float f = cam.camera ? cam.camera->far_clip : 1000.0f;
            const float v[4] = {cam.into_texture ? -1.0f : 1.0f, n, f, 1.0f / f};
            write_fast_vec(cp, v, buf, size);
            return true;
        }
        case Builtins::ScreenParams: {
            const float w = float(cam.target_w), h = float(cam.target_h);
            const float v[4] = {w, h, 1.0f + 1.0f / w, 1.0f + 1.0f / h};
            write_fast_vec(cp, v, buf, size);
            return true;
        }
        case Builtins::ZBufferParams: {
            const float n = cam.camera ? cam.camera->near_clip : 0.3f;
            const float f = cam.camera ? cam.camera->far_clip : 1000.0f;
            const float x = -1.0f + f / n;
            const float v[4] = {x, 1.0f, x / f, 1.0f / f};
            write_fast_vec(cp, v, buf, size);
            return true;
        }
        case Builtins::OrthoParams: {
            const float s = cam.camera ? cam.camera->orthographic_size : 1.0f;
            const float aspect = cam.target_h ? float(cam.target_w) / float(cam.target_h) : 1.0f;
            const float v[4] = {s * aspect, s, 0.0f, cam.camera && cam.camera->orthographic ? 1.0f : 0.0f};
            write_fast_vec(cp, v, buf, size);
            return true;
        }
        case Builtins::CameraPos: {
            Vector3 p{0, 0, 0};
            if (cam.camera && cam.camera->game_object && cam.camera->game_object->transform())
                p = cam.camera->game_object->transform()->position();
            const float v[4] = {p.x, p.y, p.z, 1.0f};
            write_fast_vec(cp, v, buf, size);
            return true;
        }
        case Builtins::ColorSpaceDouble: {
            const float v[4] = {2.0f, 2.0f, 2.0f, 2.0f};
            write_fast_vec(cp, v, buf, size);
            return true;
        }
        default: return false;
    }
}

// Writes a light uniform from a lit pass's light block.
void write_light_param(uint8_t kind, const CBParam& cp, const LightBlock& b, uint8_t* buf, size_t size) {
    if (cp.offset < 0 || size_t(cp.offset) >= size) return;
    switch (kind) {
        case LightIds::LightPos0: write_fast_vec(cp, b.light_pos, buf, size); return;
        case LightIds::LightColor0: write_fast_vec(cp, b.light_color, buf, size); return;
        case LightIds::WorldToLight: write_fast_mat(cp, b.world_to_light, buf, size); return;
        case LightIds::PosX: write_fast_vec(cp, b.pos_x, buf, size); return;
        case LightIds::PosY: write_fast_vec(cp, b.pos_y, buf, size); return;
        case LightIds::PosZ: write_fast_vec(cp, b.pos_z, buf, size); return;
        case LightIds::Atten4: write_fast_vec(cp, b.atten4, buf, size); return;
        case LightIds::VertexColors: {
            const size_t n = std::min<size_t>(8, size_t(std::max(1, cp.array_size)));
            pack_param(cp, &b.vertex_colors[0][0], n, buf + cp.offset, size - size_t(cp.offset));
            return;
        }
        case LightIds::SHAr: case LightIds::SHAg: case LightIds::SHAb: case LightIds::SHBr: case LightIds::SHBg:
        case LightIds::SHBb: case LightIds::SHC:
            write_fast_vec(cp, b.sh[kind - LightIds::SHAr], buf, size);
            return;
        case LightIds::AmbientSky: write_fast_vec(cp, b.ambient_sky, buf, size); return;
        case LightIds::AmbientEquator: write_fast_vec(cp, b.ambient_equator, buf, size); return;
        case LightIds::AmbientGround: write_fast_vec(cp, b.ambient_ground, buf, size); return;
        case LightIds::LightModelAmbient: write_fast_vec(cp, b.lightmodel_ambient, buf, size); return;
        default: return;
    }
}

bool builtin_value(int32_t id, const DrawEnv& e, float out[16]) {
    const Builtins& b = builtins();
    const uint8_t kind = b.kind_of(id);
    if (kind == Builtins::None) return false;
    const CamEnv& cam = *e.cam;
    auto mat = [&](const Matrix4& m) {
        std::memcpy(out, m.m, 64);
        return true;
    };
    auto vec = [&](float x, float y, float z, float w) {
        out[0] = x;
        out[1] = y;
        out[2] = z;
        out[3] = w;
        return true;
    };
    switch (kind) {
        case Builtins::ObjectToWorld: return mat(e.world);
        case Builtins::WorldToObject: return mat(e.world.inverse());
        case Builtins::MatrixVP: return mat(cam.vp);
        case Builtins::MatrixV: return mat(cam.view);
        case Builtins::MatrixInvV: return mat(cam.view_inverse());
        case Builtins::MatrixP: return mat(cam.proj_gpu);
        case Builtins::MatrixMVP: return mat(cam.vp * e.world);
        case Builtins::MatrixMV: return mat(cam.view * e.world);
        case Builtins::CameraProjection: return mat(cam.proj_gl);
        case Builtins::CameraInvProjection: return mat(cam.proj_gl_inverse());
        case Builtins::WorldTransformParams: return vec(0, 0, 0, 1);
        case Builtins::Time: {
            const float t = shader_time();
            return vec(t / 20, t, t * 2, t * 3);
        }
        case Builtins::SinTime: {
            const float t = shader_time();
            return vec(std::sin(t / 8), std::sin(t / 4), std::sin(t / 2), std::sin(t));
        }
        case Builtins::CosTime: {
            const float t = shader_time();
            return vec(std::cos(t / 8), std::cos(t / 4), std::cos(t / 2), std::cos(t));
        }
        case Builtins::DeltaTime: {
            const float dt = player::state.delta_time;
            return vec(dt, dt > 0 ? 1 / dt : 0, dt, dt > 0 ? 1 / dt : 0);
        }
        case Builtins::ProjectionParams: {
            const float n = cam.camera ? cam.camera->near_clip : 0.3f, f = cam.camera ? cam.camera->far_clip : 1000.0f;
            return vec(cam.into_texture ? -1.0f : 1.0f, n, f, 1 / f);
        }
        case Builtins::ScreenParams: {
            const float w = float(cam.target_w), h = float(cam.target_h);
            return vec(w, h, 1 + 1 / w, 1 + 1 / h);
        }
        case Builtins::ZBufferParams: {
            const float n = cam.camera ? cam.camera->near_clip : 0.3f, f = cam.camera ? cam.camera->far_clip : 1000.0f;
            const float x = -1 + f / n;  // reversed Z
            return vec(x, 1, x / f, 1 / f);
        }
        case Builtins::OrthoParams: {
            const float size = cam.camera ? cam.camera->orthographic_size : 1;
            const float aspect = cam.target_h ? float(cam.target_w) / float(cam.target_h) : 1;
            return vec(size * aspect, size, 0, cam.camera && cam.camera->orthographic ? 1.0f : 0.0f);
        }
        case Builtins::CameraPos: {
            Vector3 p{0, 0, 0};
            if (cam.camera && cam.camera->game_object && cam.camera->game_object->transform())
                p = cam.camera->game_object->transform()->position();
            return vec(p.x, p.y, p.z, 1);
        }
        case Builtins::ColorSpaceDouble: return vec(2, 2, 2, 2);  // gamma colour space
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
        write_builtin_param(cp.builtin_kind, cp, e.world, *e.cam, buf, size);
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

gfx::PipelineState resolve_state(const PassState& s, const Props& p, bool into_texture) {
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
    st.front_ccw = into_texture;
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

gfx::Texture* default_for(const ShaderData* sd, int32_t prop) {
    if (sd)
        if (const ShaderProperty* p = sd->property(prop)) return default_texture(p->default_texture);
    return default_texture("gray");
}

inline uint64_t next_cb_version() {
    static uint64_t g_cb_ver = 1;
    return g_cb_ver++;
}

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
std::vector<const PreparedPass*> g_pending_passes;

struct ScopedPendingPass {
    explicit ScopedPendingPass(const PreparedPass* pp) { g_pending_passes.push_back(pp); }
    ~ScopedPendingPass() { g_pending_passes.pop_back(); }
    ScopedPendingPass(const ScopedPendingPass&) = delete;
    ScopedPendingPass& operator=(const ScopedPendingPass&) = delete;
};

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

void prepare_stage(gfx::Stage stage, const ProgramVariant& v, const DrawEnv& e, const Props& p, PreparedPass& out) {
    ensure_param_meta(v);
    for (const CBLayout& cb : v.cbs) {
        if (cb.slot < 0 || cb.size <= 0) continue;
        size_t off = out.data.size();
        out.data.resize(off + size_t(cb.size), 0);
        for (const CBParam& cp : cb.params) write_param(cp, e, p, out.data.data() + off, size_t(cb.size));
        out.constants.push_back({stage, cb.slot, off, size_t(cb.size), next_cb_version()});
    }
    for (const TexBinding& tb : v.textures) {
        gfx::Texture* lt = nullptr;
        gfx::Sampler ls;
        if (g_lit_block && light_texture(tb.prop, *g_lit_block, lt, ls)) {
            out.textures.push_back({stage, tb.slot, lt ? lt : default_for(p.shader, tb.prop), tb.sampler_slot, ls});
            continue;
        }
        if (p.sub && p.sub->prop >= 0 && tb.prop == p.sub->prop) {
            gfx::Texture* g = p.sub->gpu ? p.sub->gpu : default_for(p.shader, tb.prop);
            out.textures.push_back({stage, tb.slot, g, tb.sampler_slot, p.sub->sampler});
            continue;
        }
        Texture* t = texture_of(tb.prop, p);
        gfx::Texture* g = t ? t->gpu() : nullptr;
        if (!g) g = default_for(p.shader, tb.prop);
        out.textures.push_back({stage, tb.slot, g, tb.sampler_slot, t ? t->sampler() : gfx::Sampler()});
    }
    for (const InlineSampler& is : v.samplers) {
        gfx::Sampler s;
        uint32_t filt = is.flags & 3;
        s.filter = filt == 0 ? gfx::Filter::Point : filt == 1 ? gfx::Filter::Bilinear : gfx::Filter::Trilinear;
        s.wrap_u = gfx::Wrap((is.flags >> 2) & 3);
        s.wrap_v = gfx::Wrap((is.flags >> 4) & 3);
        out.samplers.push_back({stage, is.slot, s});
    }
}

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
    out.state = resolve_state(pass.state, props, env.into_texture);
    apply_engine_stencil(out.state, g_stencil_override, g_reserved_stencil_bits);
    return true;
}

// Sends a prepared pass and draws geometry with it.
void submit_pass(const PreparedPass& pp, gfx::DrawCall geometry) {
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
    geometry.vs = pp.programs.vs;
    geometry.ps = pp.programs.ps;
    geometry.state = pp.state;
    dev->draw(geometry);
}

// GrabPass: copies the target as drawn so far into a texture and sets it as the global the shader's later passes
// sample (`pass.grab_name`, else _GrabTexture). Unnamed grabs copy for every object; a named one copies once per frame
// and target, for the first object that uses it, as Unity does. Where the device can't copy mid-frame (sceGxm) the
// texture stays as it was.
void grab(const ShaderPass& pass) {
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
    bump_texture_state_generation();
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

void bind_stage_direct(gfx::Device* dev, gfx::Stage stage, const ProgramVariant& v, const DrawEnv& e, const Props& p) {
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
        gfx::Texture* lt = nullptr;
        gfx::Sampler ls;
        if (g_lit_block && light_texture(tb.prop, *g_lit_block, lt, ls)) {
            dev->set_texture(stage, tb.slot, lt ? lt : default_for(p.shader, tb.prop));
            if (tb.sampler_slot >= 0) dev->set_sampler(stage, tb.sampler_slot, ls);
            continue;
        }
        if (p.sub && p.sub->prop >= 0 && tb.prop == p.sub->prop) {
            gfx::Texture* g = p.sub->gpu ? p.sub->gpu : default_for(p.shader, tb.prop);
            dev->set_texture(stage, tb.slot, g);
            if (tb.sampler_slot >= 0) dev->set_sampler(stage, tb.sampler_slot, p.sub->sampler);
            continue;
        }
        Texture* t = texture_of(tb.prop, p);
        gfx::Texture* g = t ? t->gpu() : nullptr;
        if (!g) g = default_for(p.shader, tb.prop);
        dev->set_texture(stage, tb.slot, g);
        if (tb.sampler_slot >= 0) dev->set_sampler(stage, tb.sampler_slot, t ? t->sampler() : gfx::Sampler());
    }
    for (const InlineSampler& is : v.samplers) {
        gfx::Sampler s;
        uint32_t filt = is.flags & 3;
        s.filter = filt == 0 ? gfx::Filter::Point : filt == 1 ? gfx::Filter::Bilinear : gfx::Filter::Trilinear;
        s.wrap_u = gfx::Wrap((is.flags >> 2) & 3);
        s.wrap_v = gfx::Wrap((is.flags >> 4) & 3);
        dev->set_sampler(stage, is.slot, s);
    }
}

void draw_pass_resolved(gfx::Device* dev, const ShaderPass& pass, const ProgramVariant& vs, const ProgramVariant& ps,
                        const PairPrograms& programs, const Props& props, const DrawEnv& env, gfx::DrawCall geometry) {
    bind_stage_direct(dev, gfx::Stage::Vertex, vs, env, props);
    bind_stage_direct(dev, gfx::Stage::Fragment, ps, env, props);
    geometry.vs = programs.vs;
    geometry.ps = programs.ps;
    geometry.state = resolve_state(pass.state, props, env.into_texture);
    apply_engine_stencil(geometry.state, g_stencil_override, g_reserved_stencil_bits);
    dev->draw(geometry);
}

// Draws geometry with one pass. `geometry` has the vertex/index part of the call filled.
void draw_pass(const ShaderData& sd, const ShaderPass& pass, const Props& props, const std::vector<std::string>& keywords,
               const DrawEnv& env, gfx::DrawCall geometry) {
    if (pass.type == 2) {
        grab(pass);
        return;
    }
    gfx::Device* dev = device();
    if (!dev || pass.type != 0) return;
    const ProgramVariant* vs = select_variant(sd, pass.vs, keywords);
    const ProgramVariant* ps = select_variant(sd, pass.ps, keywords);
    if (!vs || !ps) return;
    PairPrograms programs = pair_programs(*vs, *ps);
    if (!programs.vs || !programs.ps) return;
    draw_pass_resolved(dev, pass, *vs, *ps, programs, props, env, geometry);
}

// Sprite meshes have no normals: Unity's SpriteRenderer gives a lit shader the normal (0, 0, -1) and the tangent
// (1, 0, 0, -1). A lit draw without them reads those from a constant stream (stride 0) rather than the device's zeros,
// which a lit shader would normalize into NaN. `attribs` has room for 18.
const gfx::DrawCall& with_default_normals(const gfx::DrawCall& in, gfx::DrawCall& out, gfx::VertexAttrib* attribs) {
    bool has_n = false, has_t = false;
    for (int i = 0; i < in.attrib_count; i++) {
        has_n = has_n || in.attribs[i].semantic == gfx::Semantic::Normal;
        has_t = has_t || in.attribs[i].semantic == gfx::Semantic::Tangent;
    }
    if ((has_n && has_t) || in.stream_count >= 16 || in.stream_count < 0 || in.attrib_count > 16) return in;
    gfx::Device* dev = device();
    static gfx::Device* buf_dev = nullptr;
    static std::unique_ptr<gfx::Buffer>& buf = *new std::unique_ptr<gfx::Buffer>();  // never destroyed (exit order)
    if (buf_dev != dev || !buf) {
        const float data[8] = {0, 0, -1, 0, 1, 0, 0, -1};
        buf = dev ? dev->create_buffer(gfx::BufferKind::Vertex, sizeof data, data, gfx::BufferUsage::Static) : nullptr;
        buf_dev = dev;
    }
    if (!buf) return in;
    out = in;
    int n = 0;
    for (; n < in.attrib_count; n++) attribs[n] = in.attribs[n];
    const uint8_t s = uint8_t(in.stream_count);
    if (!has_n) attribs[n++] = {gfx::Semantic::Normal, 0, gfx::AttribFormat::Float32, 3, s, 0};
    if (!has_t) attribs[n++] = {gfx::Semantic::Tangent, 0, gfx::AttribFormat::Float32, 4, s, 16};
    out.attribs = attribs;
    out.attrib_count = n;
    out.streams[s] = {buf.get(), 0, 0};
    out.stream_count = in.stream_count + 1;
    return out;
}

const ShaderPass* add_pass_of(const SubShader& sub) {
    for (const ShaderPass& p : sub.passes)
        if (p.type == 0 && light_mode_of(p) == LightMode::ForwardAdd) return &p;
    return nullptr;
}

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

// Draws a ForwardBase pass as Unity's forward path does: the base pass with the object's ambient, main directional
// light and vertex lights, then the shader's ForwardAdd pass once per further per-pixel light, each with that light's
// keyword. The slow path (no compiled plan); the plans' is draw_lit.
void draw_pass_lit(const Material* mat, const ShaderData& sd, const SubShader& sub, const ShaderPass& base,
                   const Props& props, const std::vector<std::string>& keywords, const DrawEnv& env,
                   const gfx::DrawCall& call) {
    if (!pass_drawn_lit(mat, sd, sub, base, keywords)) {
        draw_pass(sd, base, props, keywords, env, call);
        return;
    }
    const ObjectLights& ol = object_lights();
    gfx::DrawCall nc;
    gfx::VertexAttrib na[18];
    const gfx::DrawCall& c = with_default_normals(call, nc, na);
    static std::vector<std::string> kw;
    kw.assign(keywords.begin(), keywords.end());
    add_base_keywords(kw, ol.vertex_lights);
    g_lit_block = ol.base;
    draw_pass(sd, base, props, kw, env, c);
    if (const ShaderPass* add = ol.add_count ? add_pass_of(sub) : nullptr) {
        for (uint32_t i = 0; i < ol.add_count; i++) {
            kw.assign(keywords.begin(), keywords.end());
            kw.emplace_back(add_kind_keyword(ol.add_kind[i]));
            g_lit_block = ol.add[i];
            draw_pass(sd, *add, props, kw, env, c);
        }
    }
    g_lit_block = nullptr;
}

bool pass_drawn_by_camera(const ShaderPass& p) {
    const LightMode m = light_mode_of(p);
    return m == LightMode::Unlit || m == LightMode::ForwardBase;
}

// A mesh draw call and the attribute list it points at.
struct MeshCall {
    gfx::DrawCall call;
    gfx::VertexAttrib attribs[Mesh::kChannels];
};

bool mesh_geometry(Mesh* mesh, int submesh, MeshCall& mc) {
    return mesh && mesh->geometry(submesh, mc.call, mc.attribs);
}

// --- batching ---------------------------------------------------------------------------------
//
// Consecutive items of a camera's sorted queue merge into one draw when that is provably the
// same as drawing them one by one:
//   - each has exactly one pass the camera draws, and its subshader doesn't say
//     DisableBatching = True;
//   - the pass sends the device exactly the same programs, pipeline state, constants, textures
//     and samplers for each, apart from the object matrix (compared byte for byte, prepared
//     with an identity matrix);
//   - the meshes have CPU data (readable or not), small (kMaxItemVertices), triangle or quad lists, with the same
//     channels in the same formats;
//   - and either every matrix is bit-identical (the batch draws with it, vertices untouched), or
//     the vertices are moved to world space on the CPU and drawn with an identity matrix. That
//     needs a pass whose only per-object value is unity_ObjectToWorld, read by the vertex
//     program alone, which reads no normals or tangents (all from the reflection data), and
//     whose vertex program uses the position only as mul(unity_ObjectToWorld, float4(p, 1)) in
//     FXC's mul/mad/mad/add form (render/dxbc_scan.h); finite float3 positions; and axis-aligned
//     finite matrices (no rotation or shear, bottom row 0 0 0 1). Then the GPU computes each
//     world coordinate as round(round(p * s) + t), fused mad or not (the other products are
//     exact zeros), which the CPU repeats exactly, and an identity matrix passes world
//     positions through unchanged.
// Items are never reordered, and a batch draws its items' triangles in their order, so blending
// gives the same result. Programs that read SV_VertexID, SV_InstanceID or SV_PrimitiveID (or
// another generated value) are never batched: merging renumbers vertices and primitives.

constexpr uint32_t kMaxItemVertices = 256;
constexpr uint32_t kMaxBatchVertices = 65535;  // 16-bit indices
constexpr size_t kRingVertexBytes = size_t(4) << 20, kRingIndexBytes = size_t(1) << 20;

bool batching_enabled() {
    static int on = -1;
    if (on < 0) {
        const char* e = std::getenv("RADICAL_BATCHING");
        on = !(e && std::strcmp(e, "0") == 0);
        if (!on) RLOG("render", "draw batching off (RADICAL_BATCHING=0)");
    }
    return on != 0;
}

bool subshader_disables_batching(const SubShader& sub) {
    for (auto& t : sub.tags)
        if (strcasecmp(t.first.c_str(), "DisableBatching") == 0) return strcasecmp(t.second.c_str(), "True") == 0;
    return false;
}

}  // namespace

bool programs_allow_batching(const gfx::Program* vs, const gfx::Program* ps) {
    // Merged draws renumber vertices and primitives: SV_VertexID and SV_PrimitiveID change, and
    // a program reading SV_InstanceID or a value we don't know is left alone too.
    if (!vs || !ps) return false;
    const uint32_t generated = gfx::kReadsVertexId | gfx::kReadsInstanceId | gfx::kReadsPrimitiveId | gfx::kReadsOtherSystemValue;
    return !(vs->system_values & generated) && !(ps->system_values & generated);
}

namespace {

// Bit 0: pure canonical_object_transform (no _Flip).
// Bit 1: canonical_object_transform or canonical_object_transform_with_flip (safe when _Flip == (1, 1)).
// Not cached in a static pointer map because ProgramVariant addresses can be reused across Shader
// retirement/reload; Material::PassCache caches the result per material, validated by shader_id.
uint8_t programs_cpu_transform_flags(const ProgramVariant* vs, const ProgramVariant* ps) {
    if (!vs->canonical_object_transform && !vs->canonical_object_transform_with_flip) return 0;
    const Builtins& b = builtins();
    auto reads = [](const ProgramVariant* v, int32_t prop) {
        for (const CBLayout& cb : v->cbs)
            for (const CBParam& cp : cb.params)
                if (cp.prop == prop) return true;
        return false;
    };
    bool ok = reads(vs, b.object_to_world);
    for (int32_t id : {b.world_to_object, b.matrix_mvp, b.matrix_mv, b.glstate_mvp, b.glstate_mv})
        ok = ok && !reads(vs, id) && !reads(ps, id);
    ok = ok && !reads(ps, b.object_to_world);
    for (const gfx::ProgramInput& in : pair_programs(*vs, *ps).vs->inputs)
        if (in.semantic == gfx::Semantic::Normal || in.semantic == gfx::Semantic::Tangent) ok = false;
    uint8_t flags = 0;
    if (ok) {
        if (vs->canonical_object_transform) flags |= 3u;
        else if (vs->canonical_object_transform_with_flip) flags |= 2u;
    }
    return flags;
}

bool programs_allow_cpu_transform(const ProgramVariant* vs, const ProgramVariant* ps) {
    return (programs_cpu_transform_flags(vs, ps) & 1u) != 0;
}

// A matrix whose world positions the CPU computes exactly as the GPU does (see above).
bool cpu_exact_matrix(const Matrix4& m) {
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++)
            if (r != c && m.at(r, c) != 0) return false;
    if (m.at(3, 0) != 0 || m.at(3, 1) != 0 || m.at(3, 2) != 0 || m.at(3, 3) != 1) return false;
    for (int i = 0; i < 3; i++)
        if (!std::isfinite(m.at(i, i)) || !std::isfinite(m.at(i, 3))) return false;
    return true;
}

bool cpu_affine_matrix(const Matrix4& m) {
    if (m.at(3, 0) != 0 || m.at(3, 1) != 0 || m.at(3, 2) != 0 || m.at(3, 3) != 1) return false;
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 4; c++)
            if (!std::isfinite(m.at(r, c))) return false;
    return true;
}

// float3 positions, all finite (an infinite one times a zero is NaN on the GPU).
bool cpu_exact_positions(const MeshBlob* pos) {
    if (!pos || pos->format != gfx::AttribFormat::Float32 || pos->dim != 3) return false;
    const float* f = reinterpret_cast<const float*>(pos->data());
    for (size_t i = 0, n = size_t(pos->count()) * 3; i < n; i++)
        if (!std::isfinite(f[i])) return false;
    return true;
}

// The submesh as the batcher reads it: triangles or quads from CPU data, small enough.
bool batchable_mesh(const Mesh* mesh, int submesh, uint32_t& vertices, uint32_t& indices) {
    if (!mesh || !mesh->has_cpu_data() || mesh->vertex_count() <= 0 || !mesh->has_channel(0)) return false;
    const MeshBlob* ib = mesh->indices(submesh);
    int topo = mesh->topology(submesh);
    if (!ib || (topo != 0 && topo != 2)) return false;
    vertices = uint32_t(mesh->vertex_count());
    indices = topo == 2 ? ib->count() / 4 * 6 : ib->count() / 3 * 3;
    return indices > 0 && vertices <= kMaxItemVertices;
}

bool same_layout(const Mesh* a, const Mesh* b) {
    for (int ch = 0; ch < Mesh::kChannels; ch++) {
        const MeshBlob *x = a->channel(ch), *y = b->channel(ch);
        if (!x != !y) return false;
        if (x && (x->format != y->format || x->dim != y->dim)) return false;
    }
    return true;
}

// The batches' vertices and indices: a ring buffer each, written in place (render/ring_space.h).
struct Ring {
    std::unique_ptr<gfx::Buffer> buf;
    RingSpace space;
    uint64_t buffer_gen = 0;
};
Ring g_ring[2] = {Ring{nullptr, RingSpace(kRingVertexBytes), 0}, Ring{nullptr, RingSpace(kRingIndexBytes), 0}};

struct DeviceFences final : RingFences {
    explicit DeviceFences(gfx::Device* d) : dev(d) {}
    uint64_t insert() override { return dev->insert_fence(); }
    bool done(uint64_t fence) override { return dev->fence_done(fence); }
    bool wait(uint64_t fence) override { return dev->fence_waitable(fence) && dev->wait_fence(fence); }
    gfx::Device* dev;
};

// Appends bytes to a ring buffer; returns their offset, or SIZE_MAX if there's no device.
size_t ring_write(gfx::BufferKind kind, const void* data, size_t bytes) {
    gfx::Device* dev = device();
    Ring& r = g_ring[int(kind)];
    const size_t cap = r.space.capacity();
    if (!dev || bytes > cap) return SIZE_MAX;
    DeviceFences fences(dev);
    const size_t want = (bytes + 15) & ~size_t(15);
    size_t off = r.buf ? r.space.place(want, fences) : RingSpace::kNoRoom;
    if (off == RingSpace::kNoRoom) {
        // A new buffer (the first, or the old one is full of what draws in flight read: the device frees it once they
        // are done).
        r.buf = dev->create_buffer(kind, cap, nullptr, gfx::BufferUsage::Static);
        r.space.reset();
        ++r.buffer_gen;
        if (!r.buf) return SIZE_MAX;
        off = r.space.place(want, fences);
        if (off == RingSpace::kNoRoom) return SIZE_MAX;
    }
    if (!dev->write_buffer(r.buf.get(), off, data, bytes)) return SIZE_MAX;
    return off;
}

// The rings are made at the first frame rendered, not at the first batch: on the Vita a ring's device memory (a kernel
// block of its own for the 4 MiB vertex ring, mapped for the GPU, and both cleared) took 68 ms, in whichever frame first
// batched (T2D: frame 393, in its attract sequence). The first frame is usually a loading one.
void make_rings(gfx::Device* dev) {
    static bool made = false;
    if (made || !dev || !batching_enabled()) return;
    made = true;
    for (int k = 0; k < 2; k++) {
        Ring& r = g_ring[k];
        if (r.buf) continue;
        r.buf = dev->create_buffer(gfx::BufferKind(k), r.space.capacity(), nullptr, gfx::BufferUsage::Static);
        r.space.reset();
        ++r.buffer_gen;
    }
}

// After the frame's present: the rings' ranges this frame wrote are fenced, and those the GPU is done with are free.
void rings_end_frame(gfx::Device* dev) {
    if (!dev) return;
    DeviceFences fences(dev);
    for (Ring& r : g_ring)
        if (r.buf) r.space.end_frame(fences);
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

// Whether a pass's programs, as this draw selects them, bind the texture property `prop`.
bool pass_binds(const ShaderData& sd, const ShaderPass& pass, const std::vector<std::string>& kw, int32_t prop) {
    if (prop < 0 || pass.type != 0) return false;
    for (const StageProgram* sp : {&pass.vs, &pass.ps})
        if (const ProgramVariant* v = select_variant(sd, *sp, kw))
            for (const TexBinding& tb : v->textures)
                if (tb.prop == prop) return true;
    return false;
}

void release_item(Item& it) {
    if (it.sub.page >= 0) texture_pack::release(it.sub.page);
}

struct Batch {
    std::vector<Item*> items;
    PreparedPass prepared;  // the first item's, with an identity object matrix
    const ShaderData* shader = nullptr;
    const ShaderPass* pass = nullptr;
    bool same_matrix = true;    // every item has the first one's matrix, bit for bit
    bool cpu_exact = true;      // every item's world positions can be computed on the CPU exactly
    bool cpu_allowed = false;   // the pass's programs allow it
    uint32_t vertices = 0, indices = 0;
};

Props props_of(const Item& it, const ShaderData* sd) {
    const Queued& q = *it.q;
    return Props{q.has_props ? &q.props : nullptr, &q.material->props, sd, it.sub.prop >= 0 ? &it.sub : nullptr};
}

// Draws one queued item the plain way. A page copy of the mesh is drawn only by the passes that
// bind the substituted texture (each declared to read uv0 for that sample alone); every other pass
// draws the mesh as it is, so whatever it reads uv0 for sees the mesh's own values.
void draw_item(Item& it) {
    Queued& q = *it.q;
    const ShaderData& sd = *q.material->shader->data;
    const SubShader* sub = sd.active();
    if (!sub) return;
    Mesh* source = it.source ? it.source : it.mesh;
    MeshCall page_mc, source_mc;
    const bool copied = it.mesh != source;
    const bool page_ok = mesh_geometry(it.mesh, q.submesh, page_mc);
    const bool source_ok = copied ? mesh_geometry(source, q.submesh, source_mc) : page_ok;
    Props p = props_of(it, &sd);
    DrawEnv env = make_env(q.matrix);
    for (const ShaderPass& pass : sub->passes) {
        if (!pass_drawn_by_camera(pass)) continue;
        const bool to_page = !copied || pass_binds(sd, pass, q.material->keywords, it.sub.prop);
        if (to_page ? !page_ok : !source_ok) continue;
        if (light_mode_of(pass) == LightMode::ForwardBase) {
            draw_pass_lit(q.material, sd, *sub, pass, p, q.material->keywords, env,
                          to_page ? page_mc.call : source_mc.call);
            continue;
        }
        draw_pass(sd, pass, p, q.material->keywords, env, to_page ? page_mc.call : source_mc.call);
    }
}

std::vector<uint8_t> g_batch_vertices;
std::vector<uint16_t> g_batch_indices;

bool draw_batch(Batch& b) {
    const Mesh* first = b.items[0]->mesh;
    // One stream per channel, each item's vertices after the last's: the layout every item
    // draws with on its own, so the input layout and the vertex fetch are the same.
    struct Stream {
        int ch;
        const MeshBlob* blob;
        size_t offset, stride;
    } streams[Mesh::kChannels];
    int n = 0;
    size_t bytes = 0;
    for (int ch = 0; ch < Mesh::kChannels; ch++) {
        const MeshBlob* blob = first->channel(ch);
        if (!blob || !blob->size) continue;
        size_t stride = mesh_gpu_stride(blob);
        streams[n++] = {ch, blob, bytes, stride};
        bytes += (size_t(b.vertices) * stride + 15) & ~size_t(15);
    }
    g_batch_vertices.assign(bytes, 0);
    g_batch_indices.clear();
    g_batch_indices.reserve(b.indices);
    uint32_t base = 0;
    for (Item* it : b.items) {
        const Queued* q = it->q;
        const Mesh* m = it->mesh;
        uint32_t vc = uint32_t(m->vertex_count());
        for (int s = 0; s < n; s++) {
            const MeshBlob* blob = m->channel(streams[s].ch);
            size_t es = blob->element_bytes();
            uint8_t* dst = &g_batch_vertices[streams[s].offset + size_t(base) * streams[s].stride];
            for (uint32_t v = 0; v < vc; v++) std::memcpy(dst + v * streams[s].stride, blob->data() + v * es, es);
            if (streams[s].ch == 0 && !b.same_matrix) {
                const Matrix4& w = q->matrix;
                for (uint32_t v = 0; v < vc; v++) {
                    float* p = reinterpret_cast<float*>(dst + v * streams[s].stride);
                    // As the vertex program does: the product rounded, then the add (this file is
                    // built with -ffp-contract=off, so the compiler doesn't fuse them).
                    float x = p[0] * w.at(0, 0), y = p[1] * w.at(1, 1), z = p[2] * w.at(2, 2);
                    p[0] = x + w.at(0, 3);
                    p[1] = y + w.at(1, 3);
                    p[2] = z + w.at(2, 3);
                }
            }
        }
        const MeshBlob* ib = m->indices(q->submesh);
        int32_t bv = m->base_vertex(q->submesh);
        auto idx = [&](size_t i) {
            uint32_t v = ib->format == gfx::AttribFormat::UInt32 ? reinterpret_cast<const uint32_t*>(ib->data())[i]
                                                                 : reinterpret_cast<const uint16_t*>(ib->data())[i];
            return uint16_t(int64_t(v) + bv + base);
        };
        if (m->topology(q->submesh) == 2) {
            for (size_t i = 0; i + 3 < ib->count(); i += 4)
                for (size_t k : {0, 1, 2, 0, 2, 3}) g_batch_indices.push_back(idx(i + k));
        } else {
            for (size_t i = 0, n3 = ib->count() / 3 * 3; i < n3; i++) g_batch_indices.push_back(idx(i));
        }
        base += vc;
    }
    size_t voff = ring_write(gfx::BufferKind::Vertex, g_batch_vertices.data(), g_batch_vertices.size());
    size_t ioff = ring_write(gfx::BufferKind::Index, g_batch_indices.data(), g_batch_indices.size() * 2);
    if (voff == SIZE_MAX || ioff == SIZE_MAX) return false;
    MeshCall mc;
    gfx::DrawCall& c = mc.call;
    for (int s = 0; s < n; s++) {
        gfx::VertexAttrib& a = mc.attribs[s];
        a.semantic = mesh_channel_semantic(streams[s].ch, a.index);
        a.format = streams[s].blob->format;
        a.dim = streams[s].blob->dim;
        a.stream = uint8_t(s);
        a.offset = 0;
        c.streams[s] = {g_ring[0].buf.get(), uint32_t(streams[s].stride), uint32_t(voff + streams[s].offset)};
    }
    c.attribs = mc.attribs;
    c.attrib_count = n;
    c.stream_count = n;
    c.index_buffer = g_ring[1].buf.get();
    c.index32 = false;
    c.index_count = uint32_t(g_batch_indices.size());
    c.first_index = uint32_t(ioff / 2);
    c.base_vertex = 0;
    c.topology = gfx::Topology::Triangles;
    if (b.same_matrix) {
        // Drawn with the items' own matrix: prepared again with it.
        Queued& q = *b.items[0]->q;
        Props p = props_of(*b.items[0], b.shader);
        static PreparedPass pp;
        ScopedPendingPass pin_pp(&pp);
        if (!prepare_pass(*b.shader, *b.pass, p, q.material->keywords, make_env(q.matrix), pp)) {
            pp.clear();
            return false;
        }
        submit_pass(pp, c);
        pp.clear();
    } else {
        submit_pass(b.prepared, c);
    }
    render_counters().batches++;
    render_counters().batched_draws += b.items.size();
    return true;
}

// Draws the batch, then lets go of the pages its items pinned: the device has what it needs.
void flush_batch(Batch& b) {
    if (b.items.size() == 1) draw_item(*b.items[0]);
    else if (b.items.size() > 1 && !draw_batch(b))
        for (Item* it : b.items) draw_item(*it);
    for (Item* it : b.items) release_item(*it);
    b.items.clear();
    b.prepared.clear();
}

void bind_device_target(RenderTexture* rt) {
    gfx::Device* dev = device();
    if (!dev) return;
    if (rt) {
        if (rt->released || !rt->created()) rt->create();
        dev->set_render_target(rt->color.get(), rt->depth.get());
        g_target_is_texture = true;
        g_target_rt = rt;
    } else {
        dev->set_render_target(nullptr, nullptr);
        g_target_is_texture = false;
        g_target_rt = nullptr;
    }
    dev->target_size(g_target_w, g_target_h);
    touch_gl();
}

// Snaps a pixel rect to whole-pixel edges (camera_pixel_rect already snaps camera rects from normalized edges).
Rect snap_pixel_rect(const Rect& r) {
    const int x0 = int(std::lround(r.x));
    const int y0 = int(std::lround(r.y));
    const int x1 = int(std::lround(r.x + r.width));
    const int y1 = int(std::lround(r.y + r.height));
    return {float(x0), float(y0), float(std::max(0, x1 - x0)), float(std::max(0, y1 - y0))};
}

// Sets the device viewport from a rect in Unity's pixel coordinates (origin bottom-left).
void set_pixel_viewport(const Rect& r) {
    gfx::Device* dev = device();
    if (!dev) return;
    const Rect snapped = snap_pixel_rect(r);
    g_pixel_viewport = snapped;
    gfx::Viewport v;
    v.x = int(snapped.x);
    v.width = int(snapped.width);
    v.height = int(snapped.height);
    int y = int(snapped.y);
    v.y = g_target_is_texture ? y : g_target_h - y - v.height;
    dev->set_viewport(v);
}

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

enum class PassUse { None, MainTex, Other };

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

// The device runs Cg ports instead of the game's DXBC (GXM): a declaration names the game's
// programs, and must name the Cg programs that run for them too (render/program_source.h).
#ifdef __vita__
constexpr bool kDeviceRunsCg = true;
#else
constexpr bool kDeviceRunsCg = false;
#endif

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
              const ProgramVariant*& ps) {
    if (pass.type != 0) return false;
    vs = select_variant(sd, pass.vs, kw);
    ps = select_variant(sd, pass.ps, kw);
    if (!vs || !ps) return false;
    const PairPrograms pair = pair_programs(*vs, *ps);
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
    float scratch[16] = {};
    if (!reads_param(vs, id) && !reads_param(ps, id)) return false;
    if (builtin_value(id, DrawEnv(), scratch) || derived(id).kind != Derived::None) return false;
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

// --- immediate geometry (GL and Blit) --------------------------------------------------------

struct ImmVertex {
    float pos[3];
    float uv[3];
    float color[4];
};
std::vector<ImmVertex> g_imm;
int g_imm_mode = -1;
ImmVertex g_imm_current = {{0, 0, 0}, {0, 0, 0}, {1, 1, 1, 1}};
std::unique_ptr<gfx::Buffer> g_imm_vb;

// Draws `count` vertices of `stride` bytes laid out as `attribs` from the immediate vertex buffer.
void draw_immediate_raw(const void* verts, uint32_t count, uint32_t stride, const gfx::VertexAttrib* attribs,
                        int attrib_count, gfx::Topology topo, const ShaderData& sd, int pass_index, const Props& props,
                        const std::vector<std::string>& keywords, const Matrix4& world) {
    gfx::Device* dev = device();
    if (!dev || count == 0) return;
    size_t bytes = size_t(count) * stride;
    if (!g_imm_vb || g_imm_vb->size < bytes) g_imm_vb = dev->create_buffer(gfx::BufferKind::Vertex, std::max<size_t>(bytes, 4096));
    if (!g_imm_vb) return;
    if (!dev->update_buffer(g_imm_vb.get(), verts, bytes)) return;
    gfx::DrawCall c;
    c.attribs = attribs;
    c.attrib_count = attrib_count;
    c.streams[0] = {g_imm_vb.get(), stride, 0};
    c.stream_count = 1;
    c.topology = topo;
    c.index_count = count;
    const SubShader* sub = sd.active();
    if (!sub) return;
    DrawEnv env = make_env(world);
    for (size_t i = 0; i < sub->passes.size(); i++) {
        if (pass_index >= 0 && int(i) != pass_index) continue;
        draw_pass(sd, sub->passes[i], props, keywords, env, c);
    }
}

void draw_immediate(const std::vector<ImmVertex>& tris, gfx::Topology topo, const ShaderData& sd, int pass_index,
                    const Props& props, const std::vector<std::string>& keywords, const Matrix4& world) {
    static const gfx::VertexAttrib attribs[3] = {
        {gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 3, 0, 0},
        {gfx::Semantic::TexCoord, 0, gfx::AttribFormat::Float32, 3, 0, 12},
        {gfx::Semantic::Color, 0, gfx::AttribFormat::Float32, 4, 0, 24},
    };
    draw_immediate_raw(tris.data(), uint32_t(tris.size()), uint32_t(sizeof(ImmVertex)), attribs, 3, topo, sd,
                       pass_index, props, keywords, world);
}

Material* blit_material() {
    static Material* m = nullptr;
    static bool tried = false;
    if (!tried) {
        tried = true;
        Shader* s = find_shader("Hidden/BlitCopy");
        if (!s) {
            RWARN("render", "Hidden/BlitCopy not found: Graphics.Blit without a material draws nothing");
            return nullptr;
        }
        m = new Material();
        m->name = "Hidden/BlitCopy";
        m->shader = s;
        m->hide_flags = 61;  // HideAndDontSave
        m->apply_shader_defaults();
    }
    return m;
}

}  // namespace

// The colour format an HDR camera draws its scene into, as Unity's built-in pipeline: the graphics tier's HDR mode
// (GraphicsSettings, the desktop tier), half float RGBA (FP16) or packed float RGB without alpha (R11G11B10). The
// packed format keeps 6 mantissa bits for red and green and 5 for blue, so values from 0.5 up land on every other
// 8-bit level, and the GPU rounds toward zero as it stores them: draws into it come out slightly darker than into an
// 8-bit target, which a game's look is tuned with. None for an LDR camera (allowHDR off, the tier's HDR off, or a
// device without HDR targets).
int32_t camera_hdr_format(const Camera* cam) {
    gfx::Device* dev = device();
    if (!cam || !cam->allow_hdr || !dev || !dev->hdr_targets()) return fmt::None;
    const assets::Settings& s = assets::settings();
    if (!s.tier_use_hdr) return fmt::None;
    return s.tier_hdr_mode == 2 ? fmt::B10G11R11_UFloatPack32 : fmt::R16G16B16A16_SFloat;
}

// The colour format a camera with image effects draws its scene into: its HDR format on devices with HDR targets,
// B10G11R11_UFloatPack32 when an HDR camera wants the no-alpha R11G11B10 tier on a device without HDR targets (so
// RenderTexture::create_on backs it with RGBX8 and shaders sampling camera alpha read 1, matching D3D11), else 8-bit
// RGBA.
int32_t camera_effect_format(const Camera* cam, const gfx::Device* dev) {
    if (!cam || !cam->allow_hdr) return fmt::R8G8B8A8_UNorm;
    const assets::Settings& s = assets::settings();
    if (!s.tier_use_hdr) return fmt::R8G8B8A8_UNorm;
    if (s.tier_hdr_mode == 2) return fmt::B10G11R11_UFloatPack32;
    return (dev && dev->hdr_targets()) ? fmt::R16G16B16A16_SFloat : fmt::R8G8B8A8_UNorm;
}

int32_t camera_effect_format(const Camera* cam) { return camera_effect_format(cam, device()); }

namespace {
// Whether a camera with a target texture and no image effects draws its scene into an HDR temporary and copies that
// into the target, as Unity does for an HDR camera whose target isn't a float format.
bool hdr_through_temporary(const Camera* cam, const RenderTexture* target) {
    if (!target || camera_hdr_format(cam) == fmt::None) return false;
    // The copy into the target is Graphics.Blit's: without Hidden/BlitCopy, straight into the target as before.
    if (!blit_material()) return false;
    switch (target->color_format) {
        case fmt::R16_SFloat: case fmt::R16G16_SFloat: case fmt::R16G16B16A16_SFloat: case fmt::R32_SFloat:
        case fmt::R32G32_SFloat: case fmt::R32G32B32A32_SFloat: case fmt::B10G11R11_UFloatPack32: case fmt::None:
            return false;
    }
    return true;
}

// Whether an HDR camera that draws to the screen draws through an HDR buffer, as Unity's do. Stacked on earlier
// cameras (a UI camera that clears depth only, over the frame) it carries on in the buffer they drew into, which
// reaches the screen once, at the end of the frame (render_frame's screen_accum); on its own, what's on the screen is
// copied in (unless it clears colour) and its result copied back. With the R11G11B10 tier, that's what leaves every
// pixel of a Rubinite frame on the packed format's levels: from 128 up only odd values, blue in steps of four. Only a
// camera that covers the whole screen and clears (colour, or depth only), on a device that can copy the back buffer
// mid-frame.
bool hdr_screen_through_temporary(const Camera* cam) {
    if (!cam || camera_hdr_format(cam) == fmt::None || !blit_material()) return false;
    if (cam->clear_flags < 1 || cam->clear_flags > 3) return false;
    gfx::Device* dev = device();
    if (!dev || !dev->grabs()) return false;
    int w, h;
    dev->backbuffer_size(w, h);
    Rect pr = camera_pixel_rect(cam);
    return int(pr.x) == 0 && int(pr.y) == 0 && int(pr.width) == w && int(pr.height) == h;
}

void blit_quad_rect(Texture* src, RenderTexture* dst, Material* mat, int pass, bool flip_v,
                    float u0, float v0, float u1, float v1, const Rect* dst_vp = nullptr);
void blit_quad(Texture* src, RenderTexture* dst, Material* mat, int pass, bool flip_v);

// Blits a UV sub-rectangle of `src` into all of `dst` with Hidden/BlitCopy, or clears `dst` to transparent black
// when BlitCopy has no compiled passes (e.g. headless tests) so a recycled temporary never exposes stale pixels.
void blit_or_clear(Texture* src, RenderTexture* dst, bool flip_v, float u0, float v0, float u1, float v1) {
    gfx::Device* dev = device();
    if (!dev || !dst) return;
    Material* bm = blit_material();
    if (bm && !bm->is_destroyed() && bm->shader && !bm->shader->is_destroyed() && bm->shader->data &&
        bm->shader->data->active()) {
        blit_quad_rect(src, dst, bm, -1, flip_v, u0, v0, u1, v1, nullptr);
    } else {
        bind_device_target(dst);
        set_pixel_viewport({0, 0, float(dst->width), float(dst->height)});
        const float zero[4] = {0, 0, 0, 0};
        dev->clear(true, zero, false, 0.0f, false, 0);
    }
}

// Copies the back buffer as drawn so far (or `src_rect`, in Unity pixel coordinates) into `dst`.
bool copy_screen_into(RenderTexture* dst, const Rect* src_rect = nullptr) {
    gfx::Device* dev = device();
    if (!dev || !dst || !dev->grabs()) return false;
    int w, h;
    dev->backbuffer_size(w, h);
    if (w <= 0 || h <= 0) return false;
    RenderTexture* raw = get_temporary(w, h, fmt::R8G8B8A8_UNorm, fmt::None, 1, 1, 0, 2, 1);
    bool ok = raw && raw->create() && raw->color && dev->copy_backbuffer(raw->color.get());
    if (ok) {
        float u0 = 0.0f, v0 = 0.0f, u1 = 1.0f, v1 = 1.0f;
        if (src_rect) {
            const Rect sr = snap_pixel_rect(*src_rect);
            u0 = sr.x / float(w);
            v0 = sr.y / float(h);
            u1 = (sr.x + sr.width) / float(w);
            v1 = (sr.y + sr.height) / float(h);
        }
        blit_or_clear(raw, dst, true, u0, v0, u1, v1);
    }
    if (raw) release_temporary(raw);
    return ok;
}
}  // namespace

// --- device ----------------------------------------------------------------------------------

namespace {
gfx::Device* g_test_device = nullptr;
}

void set_device_for_test(gfx::Device* dev) { g_test_device = dev; }

gfx::Device* device() {
    if (g_test_device) return g_test_device;
    static bool sized = false;
    if (!sized) {
        sized = true;
        gfx::set_window_size(player::state.screen_width, player::state.screen_height);
        gfx::set_window_title("Radical");
    }
    return gfx::device();
}

bool render_shot_failed() { return g_render_shot_failed; }

Camera* current_camera() { return g_current && !g_current->is_destroyed() ? g_current : nullptr; }
int frame_number() { return g_frame; }

RenderCounters& render_counters() {
    static RenderCounters c;
    return c;
}

// --- default textures ----------------------------------------------------------------------

gfx::Texture* default_texture(const std::string& name) {
    static std::unordered_map<std::string, std::unique_ptr<gfx::Texture>> cache;
    std::string key = name.empty() ? "gray" : name;
    auto it = cache.find(key);
    if (it != cache.end()) return it->second.get();
    uint8_t px[4] = {128, 128, 128, 128};
    if (key == "white") px[0] = px[1] = px[2] = px[3] = 255;
    else if (key == "black") px[0] = px[1] = px[2] = px[3] = 0;
    else if (key == "bump") { px[0] = 128; px[1] = 128; px[2] = 255; px[3] = 128; }
    else if (key == "red") { px[0] = 255; px[1] = px[2] = px[3] = 0; }
    gfx::Device* dev = device();
    std::unique_ptr<gfx::Texture> t;
    if (dev) {
        gfx::TextureDesc d;
        d.width = d.height = 1;
        t = dev->create_texture(d, px);
    }
    if (!t) return nullptr;
    return cache.emplace(key, std::move(t)).first->second.get();
}

// --- cameras -------------------------------------------------------------------------------

void camera_target_size(const Camera* c, int& w, int& h) {
    if (c && !c->is_destroyed() && c->target_texture && !c->target_texture->is_destroyed()) {
        if (auto* rt = dynamic_cast<RenderTexture*>(c->target_texture)) {
            w = rt->width;
            h = rt->height;
            return;
        }
    }
    w = player::state.screen_width;
    h = player::state.screen_height;
    // A query never creates the device (and its window).
    if (gfx::Device* dev = gfx::existing_device()) dev->backbuffer_size(w, h);
}

Rect camera_pixel_rect(const Camera* c) {
    int w, h;
    camera_target_size(c, w, h);
    // A camera that renders into a texture always covers all of it: rect is ignored (Camera.targetTexture).
    const bool to_texture = c && !c->is_destroyed() && c->target_texture && !c->target_texture->is_destroyed() &&
                            dynamic_cast<RenderTexture*>(c->target_texture);
    Rect r = c && !to_texture ? c->rect : Rect{0, 0, 1, 1};
    const float x0 = std::clamp(r.x, 0.0f, 1.0f), y0 = std::clamp(r.y, 0.0f, 1.0f);
    const float x1 = std::clamp(r.x + r.width, 0.0f, 1.0f), y1 = std::clamp(r.y + r.height, 0.0f, 1.0f);
    // Snap clamped normalized edges once so adjacent cameras sharing a normalized edge share the exact boundary pixel,
    // and Camera.pixelRect/pixelWidth/aspect, viewports, temporary target sizes, and sub-rect UVs all agree.
    const int px0 = int(std::lround(x0 * w));
    const int py0 = int(std::lround(y0 * h));
    const int px1 = int(std::lround(x1 * w));
    const int py1 = int(std::lround(y1 * h));
    return {float(px0), float(py0), float(std::max(0, px1 - px0)), float(std::max(0, py1 - py0))};
}

// A camera's view ignores its transform's scale, its own and its parents' (Unity's worldToCameraMatrix is the transform's
// world-to-local without scale): a camera under a scaled canvas sees the world at its real size, and its near and far
// planes stay at their distances.
Matrix4 camera_world_to_local(const Camera* c) {
    Transform* t = c && c->game_object ? c->game_object->transform() : nullptr;
    if (!t) return Matrix4::identity();
    return Matrix4::trs(t->position(), t->rotation(), {1, 1, 1}).inverse();
}

Matrix4 camera_world_to_camera(const Camera* c) { return Matrix4::scale(1, 1, -1) * camera_world_to_local(c); }

float camera_aspect(const Camera* c) {
    if (c && c->aspect > 0) return c->aspect;
    Rect pr = camera_pixel_rect(c);
    return pr.height > 0 ? pr.width / pr.height : 1;
}

Matrix4 camera_projection(const Camera* c) {
    float aspect = camera_aspect(c);
    if (!c) return Matrix4::identity();
    if (c->orthographic) {
        float s = c->orthographic_size;
        return Matrix4::ortho(-s * aspect, s * aspect, -s, s, c->near_clip, c->far_clip);
    }
    float fov = c->field_of_view > 0.0f ? c->field_of_view : 60.0f;
    Matrix4 p = Matrix4::perspective(fov, aspect, c->near_clip, c->far_clip);
    // A physical camera's lens shift, in sensor sizes: the view moves by twice it in clip space (Unity's).
    if (c->use_physical_properties && (c->lens_shift.x != 0 || c->lens_shift.y != 0)) {
        p.at(0, 2) += 2 * c->lens_shift.x;
        p.at(1, 2) += 2 * c->lens_shift.y;
    }
    return p;
}

// A screen point (pixels, origin bottom-left; z the distance from the camera) to world space.
Vector3 camera_screen_to_world(const Camera* c, const Vector3& p) {
    Rect pr = camera_pixel_rect(c);
    float nx = pr.width > 0 ? (p.x - pr.x) / pr.width * 2 - 1 : 0;
    float ny = pr.height > 0 ? (p.y - pr.y) / pr.height * 2 - 1 : 0;
    Matrix4 cam_to_world = camera_world_to_camera(c).inverse();
    Vector3 local;
    if (c->orthographic) {
        float aspect = camera_aspect(c);
        local = {nx * c->orthographic_size * aspect, ny * c->orthographic_size, -p.z};
    } else {
        Matrix4 inv = camera_projection(c).inverse();
        // A point on the ray through (nx, ny), then scaled to depth z.
        float x = inv.at(0, 0) * nx + inv.at(0, 1) * ny + inv.at(0, 2) * -1 + inv.at(0, 3);
        float y = inv.at(1, 0) * nx + inv.at(1, 1) * ny + inv.at(1, 2) * -1 + inv.at(1, 3);
        float z = inv.at(2, 0) * nx + inv.at(2, 1) * ny + inv.at(2, 2) * -1 + inv.at(2, 3);
        float w = inv.at(3, 0) * nx + inv.at(3, 1) * ny + inv.at(3, 2) * -1 + inv.at(3, 3);
        if (w != 0) {
            x /= w;
            y /= w;
            z /= w;
        }
        float s = z != 0 ? -p.z / z : 0;
        local = {x * s, y * s, -p.z};
    }
    return cam_to_world.point(local);
}

Vector3 camera_world_to_viewport(const Camera* c, const Vector3& p) {
    Vector3 local = camera_world_to_camera(c).point(p);  // camera space: looks down -z
    float depth = -local.z;
    Matrix4 proj = camera_projection(c);
    float x = proj.at(0, 0) * local.x + proj.at(0, 1) * local.y + proj.at(0, 2) * local.z + proj.at(0, 3);
    float y = proj.at(1, 0) * local.x + proj.at(1, 1) * local.y + proj.at(1, 2) * local.z + proj.at(1, 3);
    float w = proj.at(3, 0) * local.x + proj.at(3, 1) * local.y + proj.at(3, 2) * local.z + proj.at(3, 3);
    if (w == 0) return {0.5f, 0.5f, depth};
    return {(x / w + 1) * 0.5f, (y / w + 1) * 0.5f, depth};
}

Vector3 camera_viewport_to_screen(const Camera* c, const Vector3& v) {
    Rect pr = camera_pixel_rect(c);
    return {pr.x + v.x * pr.width, pr.y + v.y * pr.height, v.z};
}

void camera_screen_point_to_ray(const Camera* c, float x, float y, Vector3& origin, Vector3& direction) {
    if (!c) {
        origin = {x, y, 0};
        direction = {0, 0, 1};
        return;
    }
    Vector3 a = camera_screen_to_world(c, {x, y, c->near_clip});
    Vector3 b = camera_screen_to_world(c, {x, y, c->near_clip + 1});
    Vector3 d{b.x - a.x, b.y - a.y, b.z - a.z};
    float len = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
    if (len > 0) d = {d.x / len, d.y / len, d.z / len};
    origin = a;
    direction = d;
}

namespace {

inline Vector3 fast_local_position(const Transform* c) {
    return c->class_id == ClassID::Transform ? c->local_position : c->effective_local_position();
}

// Affine 4x4 * 4x4 (bottom row of both matrices is [0, 0, 0, 1]).
inline Matrix4 mul_affine(const Matrix4& a, const Matrix4& b) {
    Matrix4 o;
    const float* am = a.m;
    const float* bm = b.m;
    for (int col = 0; col < 3; col++) {
        const float b0 = bm[col * 4 + 0], b1 = bm[col * 4 + 1], b2 = bm[col * 4 + 2];
        o.m[col * 4 + 0] = am[0] * b0 + am[4] * b1 + am[8] * b2;
        o.m[col * 4 + 1] = am[1] * b0 + am[5] * b1 + am[9] * b2;
        o.m[col * 4 + 2] = am[2] * b0 + am[6] * b1 + am[10] * b2;
        o.m[col * 4 + 3] = 0.0f;
    }
    const float t0 = bm[12], t1 = bm[13], t2 = bm[14];
    o.m[12] = am[0] * t0 + am[4] * t1 + am[8] * t2 + am[12];
    o.m[13] = am[1] * t0 + am[5] * t1 + am[9] * t2 + am[13];
    o.m[14] = am[2] * t0 + am[6] * t1 + am[10] * t2 + am[14];
    o.m[15] = 1.0f;
    return o;
}

}  // namespace

Matrix4 transform_local_matrix(const Transform* c) {
    const Vector3 p = fast_local_position(c);
    const Quaternion& q = c->local_rotation;
    const Vector3& s = c->local_scale;
    if (q.x == 0.0f && q.y == 0.0f && q.z == 0.0f) {
        Matrix4 m = Matrix4::identity();
        m.m[0] = s.x;
        m.m[5] = s.y;
        m.m[10] = s.z;
        m.m[12] = p.x;
        m.m[13] = p.y;
        m.m[14] = p.z;
        return m;
    }
    return Matrix4::trs(p, q, s);
}

Matrix4 compose_transform_local(const Matrix4& parent, const Transform* c) {
    const Vector3 p = fast_local_position(c);
    const Quaternion& q = c->local_rotation;
    const Vector3& s = c->local_scale;
    if (q.x == 0.0f && q.y == 0.0f && q.z == 0.0f) {
        Matrix4 m = parent;
        if (p.x != 0.0f || p.y != 0.0f || p.z != 0.0f) {
            m.m[12] += m.m[0] * p.x + m.m[4] * p.y + m.m[8] * p.z;
            m.m[13] += m.m[1] * p.x + m.m[5] * p.y + m.m[9] * p.z;
            m.m[14] += m.m[2] * p.x + m.m[6] * p.y + m.m[10] * p.z;
        }
        if (s.x != 1.0f) {
            m.m[0] *= s.x;
            m.m[1] *= s.x;
            m.m[2] *= s.x;
        }
        if (s.y != 1.0f) {
            m.m[4] *= s.y;
            m.m[5] *= s.y;
            m.m[6] *= s.y;
        }
        if (s.z != 1.0f) {
            m.m[8] *= s.z;
            m.m[9] *= s.z;
            m.m[10] *= s.z;
        }
        return m;
    }
    return mul_affine(parent, Matrix4::trs(p, q, s));
}

Matrix4 transform_local_to_world(const Transform* t) {
    if (!t) return Matrix4::identity();
    Matrix4 m = Matrix4::identity();
    bool first = true;
    // Composed root first, so parent non-uniform scale & rotation compose identically to Unity.
    walk_ancestors_root_first(t, [&](const Transform* c) {
        if (first) {
            m = transform_local_matrix(c);
            first = false;
        } else {
            m = compose_transform_local(m, c);
        }
    });
    return m;
}

Matrix4 transform_world_to_local(const Transform* t) { return transform_local_to_world(t).inverse(); }

namespace {

// The camera's share of the queue, each draw resolved for it (a texture pack's substitution
// included) when the camera draws, as Unity reads a material's textures then.
std::vector<Item> resolve_queue(Camera* cam) {
    std::vector<Item> items;
    if (!cam || cam->is_destroyed()) return items;
    for (Queued& q : g_queue) {
        if (q.camera) {
            if (q.camera->is_destroyed() || q.camera != cam) continue;
        } else if (!((cam->culling_mask >> (q.layer & 31)) & 1u)) {
            continue;
        }
        if (!q.material || q.material->is_destroyed() || !q.material->shader ||
            q.material->shader->is_destroyed() || !q.material->shader->data)
            continue;
        if (!q.quad_data && (!q.mesh || q.mesh->is_destroyed())) continue;
        Item it;
        it.q = &q;
        if (q.quad_data) {
            if (q.quad_stand_in && q.quad_stand_in->is_destroyed()) q.quad_stand_in = nullptr;
            it.stand_in = q.quad_stand_in;
            if (q.quad_page >= 0 || q.quad_independent) {
                it.sub.prop = builtins().main_tex;
                it.sub.page = q.quad_page;
                it.sub.sampler = q.quad_sampler;
                it.sub.independent = q.quad_independent;
            }
            items.push_back(std::move(it));
            continue;
        }
        it.mesh = it.source = q.mesh;
        // Here, not at DrawMesh: a material's own texture is read when the camera draws, as in Unity.
        if (texture_pack::active())
            resolve_pack(q.mesh, q.submesh, *q.material->shader->data, -1, q.material->keywords,
                         Props{q.has_props ? &q.props : nullptr, &q.material->props, q.material->shader->data.get()}, it);
        items.push_back(std::move(it));
    }
    return items;
}

void draw_quad_run(Item& it, const DrawEnv& identity_env) {
    Queued& q = *it.q;
    const ShaderData& sd = *q.material->shader->data;
    const SubShader* sub = sd.active();
    if (!sub || !q.quad_data || q.quad_vert_count == 0 || q.quad_idx_count == 0) return;
    const bool had_page = it.sub.page >= 0;
    if (had_page) acquire_item(it, nullptr);
    const bool using_page = had_page && it.sub.page >= 0 && it.sub.gpu != nullptr;

    const QuadVertex* verts = &q.quad_data->vertices[q.quad_first_vert];
    std::vector<QuadVertex> unscaled;
    if (had_page && !using_page && (q.quad_ku != 1.0f || q.quad_kv != 1.0f)) {
        // Rare OOM/bad-page fallback: restore original source UVs for the stand-in's decoded source.
        unscaled.assign(verts, verts + q.quad_vert_count);
        const float inv_u = 1.0f / q.quad_ku, inv_v = 1.0f / q.quad_kv;
        for (QuadVertex& v : unscaled) {
            v.uv[0] *= inv_u;
            v.uv[1] *= inv_v;
        }
        verts = unscaled.data();
    }
    const size_t voff = ring_write(gfx::BufferKind::Vertex, verts, size_t(q.quad_vert_count) * sizeof(QuadVertex));
    const size_t ioff =
        ring_write(gfx::BufferKind::Index, &q.quad_data->indices[q.quad_first_idx], size_t(q.quad_idx_count) * 2);
    if (voff != SIZE_MAX && ioff != SIZE_MAX) {
        static const gfx::VertexAttrib attribs[2] = {
            {gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 3, 0, 0},
            {gfx::Semantic::TexCoord, 0, gfx::AttribFormat::Float32, 2, 0, 12},
        };
        gfx::DrawCall c;
        c.attribs = attribs;
        c.attrib_count = 2;
        c.streams[0] = {g_ring[0].buf.get(), uint32_t(sizeof(QuadVertex)), uint32_t(voff)};
        c.stream_count = 1;
        c.index_buffer = g_ring[1].buf.get();
        c.index32 = false;
        c.index_count = q.quad_idx_count;
        c.first_index = uint32_t(ioff / 2);
        c.base_vertex = 0;
        c.topology = gfx::Topology::Triangles;
        Props p = props_of(it, &sd);
        for (const ShaderPass& pass : sub->passes) {
            if (!pass_drawn_by_camera(pass)) continue;
            if (light_mode_of(pass) == LightMode::ForwardBase) {
                draw_pass_lit(q.material, sd, *sub, pass, p, q.material->keywords, identity_env, c);
                continue;
            }
            draw_pass(sd, pass, p, q.material->keywords, identity_env, c);
        }
    }
    release_item(it);
}

// A queued mesh's world bounds, for the point and spot lights that may reach it.
void queued_bounds(const void* ctx, Vector3& center, Vector3& extents) {
    const Queued& q = *static_cast<const Queued*>(ctx);
    const Mesh* mesh = q.mesh;
    if (!mesh || mesh->is_destroyed()) {
        center = {q.matrix.m[12], q.matrix.m[13], q.matrix.m[14]};
        extents = {0, 0, 0};
        return;
    }
    const Matrix4& m = q.matrix;
    const Vector3 lc = mesh->center, le = mesh->extents;
    center = m.point(lc);
    extents = {std::fabs(m.m[0]) * le.x + std::fabs(m.m[4]) * le.y + std::fabs(m.m[8]) * le.z,
               std::fabs(m.m[1]) * le.x + std::fabs(m.m[5]) * le.y + std::fabs(m.m[9]) * le.z,
               std::fabs(m.m[2]) * le.x + std::fabs(m.m[6]) * le.y + std::fabs(m.m[10]) * le.z};
}

void draw_items(Camera* cam, std::vector<Item>& items) {
    if (items.empty()) return;
    // Each queued item is lit by its layer and bounds (Graphics.DrawMesh's layer).
    LightTarget target;
    ScopedLightTarget scoped_target(&target);
    Vector3 cam_pos{0, 0, 0}, fwd{0, 0, 1};
    if (Transform* t = cam->game_object ? cam->game_object->transform() : nullptr) {
        cam_pos = t->position();
        fwd = rotate(t->rotation(), Vector3{0, 0, 1});
    }
    struct Key {
        Item* it;
        int queue;
        float dist;
    };
    std::vector<Key> keys;
    for (Item& it : items) {
        // The queued mesh's bounds, not a page copy's.
        Vector3 c = it.q->quad_data ? Vector3{0, 0, it.q->quad_sort_z} : it.q->matrix.point(it.q->mesh->center);
        Vector3 d{c.x - cam_pos.x, c.y - cam_pos.y, c.z - cam_pos.z};
        float dist = cam->orthographic ? d.x * fwd.x + d.y * fwd.y + d.z * fwd.z : std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
        keys.push_back({&it, it.q->material->queue(), dist});
    }
    // Queue order; transparent (above 2500) back to front; ties keep call order.
    std::stable_sort(keys.begin(), keys.end(), [](const Key& a, const Key& b) {
        if (a.queue != b.queue) return a.queue < b.queue;
        if (a.queue > 2500 && a.dist != b.dist) return a.dist > b.dist;
        return false;
    });
    // In sorted order, merging what can be merged (see "batching" above).
    static Batch batch;
    static PreparedPass cand;
    const bool batching = batching_enabled();
    const DrawEnv identity_env = make_env(Matrix4::identity());
    batch.items.clear();
    batch.prepared.clear();
    cand.clear();
    ScopedPendingPass pin_batch(&batch.prepared);
    ScopedPendingPass pin_cand(&cand);
    for (const Key& k : keys) {
        cand.clear();
        Item& it = *k.it;
        Queued& q = *it.q;
        target.layer = q.layer;
        target.bounds = q.quad_data ? nullptr : &queued_bounds;
        target.ctx = &q;
        if (q.quad_data) {
            flush_batch(batch);
            draw_quad_run(it, identity_env);
            continue;
        }
        const ShaderData& sd = *q.material->shader->data;
        const SubShader* sub = sd.active();
        if (!sub) continue;
        // A draw to another page than the pending batch's can't join it: the batch goes first, so
        // only one batch's page is pinned while this one's loads.
        if (it.sub.page >= 0 && !batch.items.empty() && batch.items[0]->sub.page != it.sub.page) flush_batch(batch);
        acquire_item(it, q.mesh);
        const ShaderPass* only = nullptr;
        int passes = 0;
        for (const ShaderPass& pass : sub->passes)
            if (pass_drawn_by_camera(pass)) {
                passes++;
                only = &pass;
            }
        uint32_t vc = 0, ic = 0;
        if (!batching || passes != 1 || pass_drawn_lit(q.material, sd, *sub, *only, q.material->keywords) ||
            subshader_disables_batching(*sub) || !batchable_mesh(it.mesh, q.submesh, vc, ic)) {
            flush_batch(batch);
            draw_item(it);
            release_item(it);
            continue;
        }
        Props p = props_of(it, &sd);
        if (!prepare_pass(sd, *only, p, q.material->keywords, identity_env, cand)) {  // draws nothing
            cand.clear();
            release_item(it);
            continue;
        }
        if (!programs_allow_batching(cand.programs.vs, cand.programs.ps)) {
            cand.clear();
            flush_batch(batch);
            draw_item(it);
            release_item(it);
            continue;
        }
        bool exact = cpu_exact_matrix(q.matrix) && cpu_exact_positions(it.mesh->channel(0));
        if (!batch.items.empty()) {
            Item& f = *batch.items[0];
            bool same = batch.same_matrix && std::memcmp(f.q->matrix.m, q.matrix.m, sizeof q.matrix.m) == 0;
            bool fits = batch.vertices + vc <= kMaxBatchVertices && same_layout(f.mesh, it.mesh) && batch.shader == &sd &&
                        batch.pass == only && same_pass(batch.prepared, cand);
            if (fits && (same || (batch.cpu_allowed && batch.cpu_exact && exact))) {
                batch.items.push_back(&it);
                batch.same_matrix = same;
                batch.cpu_exact = batch.cpu_exact && exact;
                batch.vertices += vc;
                batch.indices += ic;
                continue;
            }
            flush_batch(batch);
        }
        batch.items.push_back(&it);
        std::swap(batch.prepared, cand);
        batch.shader = &sd;
        batch.pass = only;
        batch.same_matrix = true;
        batch.cpu_exact = exact;
        batch.cpu_allowed = programs_allow_cpu_transform(batch.prepared.vs, batch.prepared.ps);
        batch.vertices = vc;
        batch.indices = ic;
    }
    cand.clear();
    flush_batch(batch);
}

void end_of_camera(Camera* cam) {
    // Items for this camera are drawn once.
    g_queue.erase(std::remove_if(g_queue.begin(), g_queue.end(), [&](const Queued& q) { return q.camera == cam; }),
                  g_queue.end());
}

}  // namespace

void render_camera_scene(Camera* cam) {
    gfx::Device* dev = device();
    if (!cam || cam->is_destroyed() || !dev) return;
    // Camera.Render may come from a script mid-frame (OnPostRender, OnRenderObject): what it changes is put back,
    // the active target, the current camera, the viewport and the GL matrices, for the GL / DrawMeshNow draws after it.
    RenderTexture* saved = g_active;
    Camera* saved_cam = g_current;
    const Rect saved_viewport = g_pixel_viewport;
    const MatrixState saved_gl = g_gl;
    g_current = cam;
    touch_gl();
    auto* target = (cam->target_texture && !cam->target_texture->is_destroyed())
                       ? dynamic_cast<RenderTexture*>(cam->target_texture)
                       : nullptr;
    begin_camera_lighting();
    std::vector<Item> items = resolve_queue(cam);
    g_active = target;
    bind_device_target(target);
    set_pixel_viewport(camera_pixel_rect(cam));
    g_gl.view = camera_world_to_camera(cam);
    g_gl.proj = camera_projection(cam);
    g_gl.world = Matrix4::identity();
    touch_gl();
    const float bg[4] = {cam->background.r, cam->background.g, cam->background.b, cam->background.a};
    int cf = cam->clear_flags;
    if (cf == 1 || cf == 2) dev->clear(true, bg, true, 0.0f, true, 0);
    else if (cf == 3) dev->clear(false, bg, true, 0.0f, true, 0);
    draw_items(cam, items);
    render_camera_scene_components(cam, -1);
    items.clear();
    end_of_camera(cam);
    g_current = saved_cam;
    if (saved && saved->is_destroyed()) saved = nullptr;
    g_active = saved;
    bind_device_target(saved);
    set_pixel_viewport(saved_viewport);
    g_gl = saved_gl;
    touch_gl();
}

Rect pixel_viewport() { return g_pixel_viewport; }

void set_render_probe_hooks(const RenderProbeHooks& hooks) { g_render_probe_hooks = hooks; }

void render_frame(const std::vector<Camera*>& cameras, const CameraHooks& hooks, const std::string& where) {
    static int64_t g_render_frame_stamp = 0;
    const int64_t particle_bounds_stamp = ++g_render_frame_stamp;
    gfx::Device* dev = device();
    if (!dev) {
        RERROR_ONCE("render", "no GPU device available; rendering skipped (on headless Linux with DXVK-native, run under xvfb-run)");
    }
    if (dev && !dev->pump_events()) player::state.quit_requested = true;
    make_rings(dev);
    {
        static profile::Counter* const c_prep_canv = profile::counter("render: prepare_canvases");
        profile::Scope sc(c_prep_canv);
        prepare_canvases();
    }
    std::vector<Camera*> cams;
    cams.reserve(cameras.size());
    for (Camera* c : cameras)
        if (c && !c->is_destroyed()) cams.push_back(c);
    std::stable_sort(cams.begin(), cams.end(), [](Camera* a, Camera* b) {
        bool ta = a->target_texture != nullptr && !a->target_texture->is_destroyed();
        bool tb = b->target_texture != nullptr && !b->target_texture->is_destroyed();
        if (ta != tb) return ta;
        return a->depth < b->depth;
    });
    if (g_render_probe_hooks.before_cameras) g_render_probe_hooks.before_cameras(cams);
    if (dev && dev->gpu_profiling()) dev->gpu_frame_begin(g_frame);
    RenderTexture* saved_active = g_active;
    auto live_camera = [](Camera* c) {
        return c && !c->is_destroyed() && c->enabled && c->game_object && !c->game_object->is_destroyed() &&
               player::active_in_hierarchy(c->game_object);
    };
    auto live_target = [](Camera* c) -> RenderTexture* {
        if (!c || c->is_destroyed() || !c->target_texture || c->target_texture->is_destroyed()) return nullptr;
        return dynamic_cast<RenderTexture*>(c->target_texture);
    };
    // If a later screen camera has image effects (OnRenderImage) without clearing color, earlier
    // screen cameras accumulate into a shared temporary target so the effect receives their output.
    // The later screen camera that will take what is drawn so far (one with effects, or an HDR one drawing through
    // an HDR buffer, that doesn't clear colour), or null. The accumulated screen is allocated in that camera's effect
    // format, so an HDR camera stacked on earlier ones carries on in their HDR buffer, as Unity's stacked HDR cameras
    // do: an effect's result stays in the packed format (R11G11B10 stores rounding toward zero) and reaches the
    // screen once, at the end, instead of being rounded to 8 bits and stored again by the next camera.
    auto screen_accum_consumer = [&](size_t start_idx) -> Camera* {
        for (size_t j = start_idx; j < cams.size(); j++) {
            Camera* c = cams[j];
            if (!live_camera(c) || live_target(c) != nullptr) continue;
            int eff = hooks.image_effect_count ? hooks.image_effect_count(c) : 0;
            bool clears_color = (c->clear_flags == 1 || c->clear_flags == 2);
            if ((eff > 0 || hdr_screen_through_temporary(c)) && !clears_color) return c;
            if (clears_color) return nullptr;
        }
        return nullptr;
    };
    RenderTexture* screen_accum = nullptr;
    bool drew_to_backbuffer = false;
    auto flush_screen_accum = [&]() {
        if (screen_accum && !screen_accum->is_destroyed()) {
            // Clear g_current around the flush so blit_quad writes the full back buffer, not the incoming camera's rect.
            Camera* saved_cur = g_current;
            g_current = nullptr;
            touch_gl();
            {
                if (dev && dev->gpu_profiling()) dev->gpu_set_pass_label("FinalResolve");
                gfx::ScopedGpuStage gpu_resolve(dev, gfx::Device::GpuStage::FinalResolve);
                blit(screen_accum, nullptr, nullptr, -1);
            }
            g_current = saved_cur;
            touch_gl();
            drew_to_backbuffer = true;
            release_temporary(screen_accum);
        }
        screen_accum = nullptr;
    };
    auto covers_whole_screen = [&](const Rect& pr) {
        if (!dev) return true;
        int bw, bh;
        dev->backbuffer_size(bw, bh);
        return int(pr.x) <= 0 && int(pr.y) <= 0 && int(pr.width) >= bw && int(pr.height) >= bh;
    };
    auto init_temp_from_screen = [&](RenderTexture* dst, const Rect* src_rect = nullptr) {
        if (!dst) return;
        // Only copy from the back buffer when an earlier camera in this frame actually drew to it; before any
        // screen draw this frame, the back buffer holds a previous frame (undefined under FLIP_DISCARD, and a
        // post-process feedback loop for non-clearing first cameras). Clear to zero so recycled temporaries
        // never expose stale pixels.
        gfx::ScopedGpuStage gpu_hdr(dev, gfx::Device::GpuStage::HdrCopy);
        if (drew_to_backbuffer && copy_screen_into(dst, src_rect)) return;
        if (dev) {
            bind_device_target(dst);
            set_pixel_viewport({0, 0, float(dst->width), float(dst->height)});
            const float zero[4] = {0, 0, 0, 0};
            dev->clear(true, zero, false, 0.0f, false, 0);
        }
    };
    for (size_t ci = 0; ci < cams.size(); ci++) {
        Camera* cam = cams[ci];
        // Earlier cameras' callbacks (OnPreRender/OnPostRender/OnRenderImage) may have destroyed or disabled this camera.
        if (!live_camera(cam)) continue;
        g_current = cam;
        touch_gl();
        if (hooks.pre_cull) hooks.pre_cull(cam);
        if (!live_camera(cam)) {
            g_current = nullptr;
            touch_gl();
            continue;
        }
        // Unity's order: OnPreCull, the cull (OnBecameVisible, render/visibility.h), OnPreRender, then the draw. The cull
        // runs in render_camera_scene_components; `prepare` is what comes between it and the draw.
        int effects = 0;
        RenderTexture* target = nullptr;
        RenderTexture* scene = nullptr;
        RenderTexture* src = nullptr;
        bool own_src = false;
        bool clears_color = false;
        Rect cam_pr{};
        bool full_screen = false;
        bool camera_gone = false;
        std::vector<Item> items;
        std::optional<gfx::ScopedGpuStage> gpu_scene_stage;
        const std::function<bool()> prepare = [&]() -> bool {
            if (hooks.pre_render) hooks.pre_render(cam);
            if (!live_camera(cam)) {
                camera_gone = true;
                return false;
            }
            effects = hooks.image_effect_count ? hooks.image_effect_count(cam) : 0;
            target = live_target(cam);
            scene = target;
            clears_color = (cam->clear_flags == 1 || cam->clear_flags == 2);
            cam_pr = camera_pixel_rect(cam);
            full_screen = !target && covers_whole_screen(cam_pr);
            const int cam_w = std::max(1, int(cam_pr.width));
            const int cam_h = std::max(1, int(cam_pr.height));
            if (!target) {
                if (screen_accum && screen_accum->is_destroyed()) screen_accum = nullptr;
                if (clears_color && screen_accum) {
                    if (full_screen) {
                        release_temporary(screen_accum);
                        screen_accum = nullptr;
                    } else {
                        flush_screen_accum();
                    }
                }
                if (effects > 0) {
                    if (!clears_color && screen_accum && full_screen) {
                        src = screen_accum;
                        screen_accum = nullptr;
                        own_src = true;
                    } else {
                        src = get_temporary(cam_w, cam_h, camera_effect_format(cam), fmt::D24_UNorm_S8_UInt, 1, 1, 0, 2, 1);
                        own_src = true;
                        if (src && !clears_color) {
                            if (screen_accum) {
                                float u0 = cam_pr.x / float(screen_accum->width);
                                float v0 = cam_pr.y / float(screen_accum->height);
                                float u1 = (cam_pr.x + cam_pr.width) / float(screen_accum->width);
                                float v1 = (cam_pr.y + cam_pr.height) / float(screen_accum->height);
                                {
                                    gfx::ScopedGpuStage gpu_hdr(dev, gfx::Device::GpuStage::HdrCopy);
                                    blit_or_clear(screen_accum, src, false, u0, v0, u1, v1);
                                }
                                if (!screen_accum_consumer(ci + 1)) flush_screen_accum();
                            } else {
                                init_temp_from_screen(src, full_screen ? nullptr : &cam_pr);
                            }
                        }
                    }
                    scene = src;
                } else if (screen_accum) {
                    if (hdr_screen_through_temporary(cam) || screen_accum_consumer(ci + 1)) {
                        scene = screen_accum;
                    } else {
                        flush_screen_accum();
                    }
                } else if (Camera* consumer = screen_accum_consumer(ci + 1)) {
                    int w, h;
                    camera_target_size(cam, w, h);
                    screen_accum = get_temporary(w, h, camera_effect_format(consumer), fmt::D24_UNorm_S8_UInt, 1, 1, 0, 2, 1);
                    if (screen_accum && !(clears_color && full_screen)) init_temp_from_screen(screen_accum);
                    scene = screen_accum;
                } else if (hdr_screen_through_temporary(cam)) {
                    int w, h;
                    camera_target_size(cam, w, h);
                    src = get_temporary(w, h, camera_hdr_format(cam), fmt::D24_UNorm_S8_UInt, 1, 1, 0, 2, 1);
                    bool copied = clears_color;
                    if (src && !clears_color) {
                        if (!drew_to_backbuffer) {
                            init_temp_from_screen(src);
                            copied = true;
                        } else {
                            gfx::ScopedGpuStage gpu_hdr(dev, gfx::Device::GpuStage::HdrCopy);
                            copied = copy_screen_into(src);
                        }
                    }
                    if (src && copied) {
                        own_src = true;
                        scene = src;
                    } else {
                        if (src) release_temporary(src);
                        src = nullptr;  // straight to the screen
                    }
                }
            } else if (effects > 0 || hdr_through_temporary(cam, target)) {
                int w, h;
                camera_target_size(cam, w, h);
                src = get_temporary(w, h, camera_effect_format(cam), fmt::D24_UNorm_S8_UInt, 1, 1, 0, 2, 1);
                own_src = true;
                if (!clears_color) {
                    gfx::ScopedGpuStage gpu_hdr(dev, gfx::Device::GpuStage::HdrCopy);
                    blit(target, src, nullptr, -1);
                }
                scene = src;
            }
            begin_camera_lighting();
            items = resolve_queue(cam);
            g_active = scene;
            bind_device_target(scene);
            // A camera's own effects/HDR buffer (`src`) is sized to its pixel rect, so drawing covers all of `src`;
            // the back buffer and shared `screen_accum` are screen-sized and use the camera's pixel rect directly.
            set_pixel_viewport(src ? Rect{0, 0, float(src->width), float(src->height)} : cam_pr);
            g_gl.view = camera_world_to_camera(cam);
            g_gl.proj = camera_projection(cam);
            g_gl.world = Matrix4::identity();
            touch_gl();
            if (dev) {
                if (dev->gpu_profiling())
                    dev->gpu_set_pass_label(cam->game_object && !cam->game_object->name.empty() ? cam->game_object->name.c_str()
                                                                                                : "Camera");
                gpu_scene_stage.emplace(dev, gfx::Device::GpuStage::SceneDraw);
                const float bg[4] = {cam->background.r, cam->background.g, cam->background.b, cam->background.a};
                int cf = cam->clear_flags;
                if (cf == 1 || cf == 2) dev->clear(true, bg, true, 0.0f, true, 0);
                else if (cf == 3) dev->clear(false, bg, true, 0.0f, true, 0);
                if (!items.empty()) {
                    static profile::Counter* const c_draw_items = profile::counter("render: draw_items");
                    profile::Scope sc(c_draw_items);
                    draw_items(cam, items);
                }
            }
            return true;
        };
        if (dev) {
            render_camera_scene_components(cam, particle_bounds_stamp, &prepare);
            if (!camera_gone && !scene) drew_to_backbuffer = true;
        } else {
            prepare();
        }
        gpu_scene_stage.reset();
        if (camera_gone) {
            g_current = nullptr;
            touch_gl();
            continue;
        }
        items.clear();  // the page copies its draws held go before the queue does
        end_of_camera(cam);
        if (hooks.render_object) {
            gfx::ScopedGpuStage gpu_scene(dev, gfx::Device::GpuStage::SceneDraw);
            hooks.render_object(cam);
        }
        if (cam->is_destroyed() || !cam->game_object || cam->game_object->is_destroyed()) {
            if (own_src && src && !src->is_destroyed()) release_temporary(src);
            g_current = nullptr;
            touch_gl();
            continue;
        }
        if (hooks.post_render) hooks.post_render(cam);
        if (cam->is_destroyed() || !cam->game_object || cam->game_object->is_destroyed()) {
            if (own_src && src && !src->is_destroyed()) release_temporary(src);
            g_current = nullptr;
            touch_gl();
            continue;
        }
        if (effects > 0 && src && !src->is_destroyed()) {
            target = live_target(cam);
            RenderTexture* final_out = target && !target->is_destroyed() ? target : nullptr;
            Camera* consumer = final_out ? nullptr : screen_accum_consumer(ci + 1);
            if (!consumer && screen_accum) flush_screen_accum();
            RenderTexture* composite_accum = nullptr;
            if (consumer) {
                int bw = src->width, bh = src->height;
                camera_target_size(cam, bw, bh);
                if (!full_screen) {
                    // Partial-rect effects camera followed by a screen_accum consumer: run effects into a rect-sized
                    // temporary, then composite into the full-screen screen_accum at cam_pr so pixels outside survive.
                    if (!screen_accum || screen_accum->is_destroyed()) {
                        screen_accum = get_temporary(bw, bh, camera_effect_format(consumer), fmt::D24_UNorm_S8_UInt, 1, 1, 0, 2, 1);
                        if (screen_accum) init_temp_from_screen(screen_accum);
                    }
                    if (screen_accum) {
                        if (RenderTexture* tmp = get_temporary(src->width, src->height, src->color_format, fmt::None, 1, 1, 0, 2, 1)) {
                            composite_accum = screen_accum;
                            final_out = tmp;
                        } else {
                            flush_screen_accum();
                        }
                    }
                } else {
                    screen_accum = get_temporary(bw, bh, camera_effect_format(consumer), fmt::D24_UNorm_S8_UInt, 1, 1, 0, 2, 1);
                    final_out = screen_accum;
                }
            }
            static profile::Counter* const c_img_fx = profile::counter("render: image_effects");
            profile::Scope sc_fx(c_img_fx);
            RenderTexture* in = src;
            for (int i = 0; i < effects; i++) {
                if (!in || in->is_destroyed()) break;
                RenderTexture* out = i + 1 < effects
                                         ? get_temporary(in->width, in->height, in->color_format, fmt::None, 1, 1, 0, 2, 1)
                                         : final_out;
                g_active = in;
                bind_device_target(in);
                if (hooks.image_effect) {
                    if (dev && dev->gpu_profiling()) dev->gpu_set_pass_label("PostProcess");
                    gfx::ScopedGpuStage gpu_pp(dev, gfx::Device::GpuStage::PostProcess);
                    hooks.image_effect(cam, i, in, out);
                }
                if (in != src && !in->is_destroyed()) release_temporary(in);
                if (cam->is_destroyed() || !cam->game_object || cam->game_object->is_destroyed()) {
                    if (out && out != final_out && !out->is_destroyed()) release_temporary(out);
                    in = nullptr;
                    break;
                }
                in = (out && !out->is_destroyed()) ? out : nullptr;
            }
            if (composite_accum) {
                if (!composite_accum->is_destroyed() && in && in == final_out && !final_out->is_destroyed()) {
                    gfx::ScopedGpuStage gpu_pp(dev, gfx::Device::GpuStage::PostProcess);
                    blit_quad_rect(final_out, composite_accum, nullptr, -1, false, 0.0f, 0.0f, 1.0f, 1.0f, &cam_pr);
                }
                if (final_out && !final_out->is_destroyed()) release_temporary(final_out);
            } else if (!final_out) {
                drew_to_backbuffer = true;
            }
            if (own_src && src && !src->is_destroyed()) release_temporary(src);
        } else if (own_src && src && !src->is_destroyed()) {
            // An HDR camera without image effects: its scene goes into the target, or back onto the screen, as it is
            // (clamped to the target's range by the store).
            if (RenderTexture* t = live_target(cam)) {
                gfx::ScopedGpuStage gpu_hdr(dev, gfx::Device::GpuStage::HdrCopy);
                blit(src, t, nullptr, -1);
            } else if (!cam->target_texture) {
                gfx::ScopedGpuStage gpu_resolve(dev, gfx::Device::GpuStage::FinalResolve);
                blit(src, nullptr, nullptr, -1);
                drew_to_backbuffer = true;
            }
            release_temporary(src);
        }
        g_current = nullptr;
        touch_gl();
    }
    flush_screen_accum();
    if (saved_active && saved_active->is_destroyed()) saved_active = nullptr;
    g_active = saved_active;
    bind_device_target(g_active);
    if (dev) {
        static profile::Counter* const c_overlay = profile::counter("render: overlay_canvases");
        profile::Scope sc_ov(c_overlay);
        if (dev->gpu_profiling()) dev->gpu_set_pass_label("UiCanvas");
        gfx::ScopedGpuStage gpu_ui(dev, gfx::Device::GpuStage::UiCanvas);
        render_overlay_canvases();
    }
    cams.erase(std::remove_if(cams.begin(), cams.end(), [](Camera* c) { return !c || c->is_destroyed(); }), cams.end());
    if (dev && dev->gpu_profiling()) {
        dev->gpu_set_pass_label(nullptr);
        dev->gpu_frame_end();
    }
    capture_render_shots(cams);
    write_requested_screenshots();
    if (g_render_probe_hooks.after_cameras) g_render_probe_hooks.after_cameras(cams, hooks);
    if (dev) {
        static profile::Counter* const c_present = profile::counter("render: present");
        profile::Scope sc_pres(c_present);
        dev->present(player::present_interval());
        player::timing::exclude_from_frame_work(dev->take_present_wait_seconds());
    }
    rings_end_frame(dev);
    geometry::end_frame(g_frame);
    // Items for no particular camera live for the frame.
    g_queue.erase(std::remove_if(g_queue.begin(), g_queue.end(), [](const Queued& q) { return q.camera == nullptr; }),
                  g_queue.end());
    drop_destroyed_references();
    // Temporaries unused for a while give back their memory when idle pool exceeds its budget.
    trim_temporary_pool();
    // RenderTexture.Release() since the frame began: the device textures go now.
    for (Object* o : objects_of_class_raw(ClassID::RenderTexture)) {
        auto* rt = static_cast<RenderTexture*>(o);
        if (rt && !rt->is_destroyed() && rt->released) {
            rt->release();
            rt->released = false;
        }
    }
    g_frame++;
    (void)where;
}

// --- immediate drawing -----------------------------------------------------------------------

RenderTexture* active_target() { return g_active; }

void request_screenshot(const std::string& path) { g_screenshot_requests.push_back(path); }

void set_active_target(RenderTexture* rt) {
    g_active = rt;
    bind_device_target(rt);
    set_pixel_viewport({0, 0, float(g_target_w), float(g_target_h)});
}

void unbind_render_target(RenderTexture* rt) {
    if (!rt) return;
    if (g_active == rt) {
        set_active_target(nullptr);
    } else if (g_target_rt == rt) {
        bind_device_target(nullptr);
    }
}

bool set_pass(Material* m, int pass) {
    g_pass = PassSnapshot();
    if (!m || m->is_destroyed() || !m->shader || m->shader->is_destroyed() || !m->shader->data) return false;
    const SubShader* sub = m->shader->data->active();
    if (!sub || pass < 0 || size_t(pass) >= sub->passes.size()) return false;
    g_pass.valid = true;
    g_pass.shader = m->shader->data;
    g_pass.pass = pass;
    g_pass.props = m->props;
    g_pass.keywords = m->keywords;
    return true;
}

void draw_mesh_now(Mesh* mesh, int submesh, const Matrix4& model) {
    render_counters().draw_mesh_now++;
    if (!g_pass.valid || !mesh || mesh->is_destroyed() || !device()) return;
    const SubShader* sub = g_pass.shader->active();
    if (!sub) return;
    Props p{nullptr, &g_pass.props, g_pass.shader.get()};
    // A texture pack's substitution, resolved at the draw from SetPass's properties.
    Item it;
    it.mesh = it.source = mesh;
    if (texture_pack::active()) {
        resolve_pack(mesh, submesh, *g_pass.shader, g_pass.pass, g_pass.keywords, p, it);
        acquire_item(it, mesh);
        if (it.sub.prop >= 0) p.sub = &it.sub;
    }
    DrawEnv env = make_env(model);
    int first = submesh < 0 ? 0 : submesh, last = submesh < 0 ? it.mesh->submesh_count() - 1 : submesh;
    for (int s = first; s <= last; s++) {
        MeshCall mc;
        if (!mesh_geometry(it.mesh, s, mc)) continue;
        draw_pass(*g_pass.shader, sub->passes[size_t(g_pass.pass)], p, g_pass.keywords, env, mc.call);
    }
    release_item(it);
}

namespace {
void blit_quad(Texture* src, RenderTexture* dst, Material* mat, int pass, bool flip_v);
}

void blit(Texture* src, RenderTexture* dst, Material* mat, int pass) { blit_quad(src, dst, mat, pass, false); }

namespace {
// Graphics.Blit's quad; flip_v samples the source upside down (a copy of the back buffer, which is stored the other
// way up from what a render texture holds). (u0, v0)-(u1, v1) selects a sub-rect of src in Unity UV coordinates
// (origin bottom-left); dst_vp, when set, restricts the destination viewport.
void blit_quad_rect(Texture* src, RenderTexture* dst, Material* mat, int pass, bool flip_v,
                    float u0, float v0, float u1, float v1, const Rect* dst_vp) {
    if (src && src->is_destroyed()) src = nullptr;
    if (dst && dst->is_destroyed()) dst = nullptr;
    if (!mat) mat = blit_material();
    if (!mat || mat->is_destroyed() || !mat->shader || mat->shader->is_destroyed() || !mat->shader->data || !device())
        return;
    // Graphics.Blit sets the material's main texture to the source.
    mat->props.set_texture(builtins().main_tex, src);
    MatrixState saved = g_gl;
    set_active_target(dst);
    if (dst_vp) set_pixel_viewport(*dst_vp);
    else if (!dst && g_current) set_pixel_viewport(camera_pixel_rect(g_current));
    g_gl.view = Matrix4::identity();
    g_gl.world = Matrix4::identity();
    g_gl.proj = Matrix4::ortho(0, 1, 0, 1, -1, 100);
    touch_gl();
    const float tv0 = flip_v ? (1.0f - v0) : v0, tv1 = flip_v ? (1.0f - v1) : v1;
    std::vector<ImmVertex> v = {
        {{0, 0, 0.1f}, {u0, tv0, 0}, {1, 1, 1, 1}}, {{0, 1, 0.1f}, {u0, tv1, 0}, {1, 1, 1, 1}}, {{1, 1, 0.1f}, {u1, tv1, 0}, {1, 1, 1, 1}},
        {{0, 0, 0.1f}, {u0, tv0, 0}, {1, 1, 1, 1}}, {{1, 1, 0.1f}, {u1, tv1, 0}, {1, 1, 1, 1}}, {{1, 0, 0.1f}, {u1, tv0, 0}, {1, 1, 1, 1}},
    };
    Props p{nullptr, &mat->props, mat->shader->data.get()};
    draw_immediate(v, gfx::Topology::Triangles, *mat->shader->data, pass, p, mat->keywords, Matrix4::identity());
    g_gl = saved;
    touch_gl();
}

void blit_quad(Texture* src, RenderTexture* dst, Material* mat, int pass, bool flip_v) {
    blit_quad_rect(src, dst, mat, pass, flip_v, 0.0f, 0.0f, 1.0f, 1.0f, nullptr);
}
}  // namespace

// Graphics.BlitMultiTap, as Unity 6's player does it (conformance probe blitmultitap): every pass of `mat` draws a
// full-screen quad into `dst` (left active), with the source bound as _MainTex for the draw only (the material's own
// _MainTex is left as it was) and _BlurOffsets = (offsets[0], 0, 0) set on the material. The quad has four texture
// coordinates: TEXCOORDi is the quad's UV plus offsets[i] in source texels, (u, v, 0, 1); one without an offset is
// (0, 0, 0, 1), offsets after the fourth are ignored, and TEXCOORD4 to 7 read TEXCOORD3 (Unity gives a shader input
// the vertex lacks the last texture coordinate it has).
void blit_multi_tap(Texture* src, RenderTexture* dst, Material* mat, const Vector2* offsets, int count) {
    if (src && src->is_destroyed()) src = nullptr;
    if (dst && dst->is_destroyed()) dst = nullptr;
    if (!mat || mat->is_destroyed() || !mat->shader || mat->shader->is_destroyed() || !mat->shader->data || !device())
        return;
    static const int32_t blur_offsets = property_id("_BlurOffsets");
    if (count > 0) {
        const float bo[4] = {offsets[0].x, offsets[0].y, 0.0f, 0.0f};
        mat->props.set_vector(blur_offsets, bo);
    }
    PropertySheet bound;
    bound.set_texture(builtins().main_tex, src);
    const float du = src && src->width > 0 ? 1.0f / float(src->width) : 0.0f;
    const float dv = src && src->height > 0 ? 1.0f / float(src->height) : 0.0f;

    constexpr int kTaps = 4;
    struct TapVertex {
        float pos[3];
        float color[4];
        float uv[kTaps][4];
    };
    const int taps = std::min(count, kTaps);
    auto corner = [&](float x, float y) {
        TapVertex v{{x, y, 0.1f}, {1, 1, 1, 1}, {}};
        for (int i = 0; i < kTaps; i++) {
            v.uv[i][3] = 1.0f;
            if (i < taps) {
                v.uv[i][0] = x + offsets[i].x * du;
                v.uv[i][1] = y + offsets[i].y * dv;
            }
        }
        return v;
    };
    const TapVertex verts[6] = {corner(0, 0), corner(0, 1), corner(1, 1), corner(0, 0), corner(1, 1), corner(1, 0)};
    static const gfx::VertexAttrib attribs[] = {
        {gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 3, 0, offsetof(TapVertex, pos)},
        {gfx::Semantic::Color, 0, gfx::AttribFormat::Float32, 4, 0, offsetof(TapVertex, color)},
        {gfx::Semantic::TexCoord, 0, gfx::AttribFormat::Float32, 4, 0, offsetof(TapVertex, uv[0])},
        {gfx::Semantic::TexCoord, 1, gfx::AttribFormat::Float32, 4, 0, offsetof(TapVertex, uv[1])},
        {gfx::Semantic::TexCoord, 2, gfx::AttribFormat::Float32, 4, 0, offsetof(TapVertex, uv[2])},
        {gfx::Semantic::TexCoord, 3, gfx::AttribFormat::Float32, 4, 0, offsetof(TapVertex, uv[3])},
        {gfx::Semantic::TexCoord, 4, gfx::AttribFormat::Float32, 4, 0, offsetof(TapVertex, uv[3])},
        {gfx::Semantic::TexCoord, 5, gfx::AttribFormat::Float32, 4, 0, offsetof(TapVertex, uv[3])},
        {gfx::Semantic::TexCoord, 6, gfx::AttribFormat::Float32, 4, 0, offsetof(TapVertex, uv[3])},
        {gfx::Semantic::TexCoord, 7, gfx::AttribFormat::Float32, 4, 0, offsetof(TapVertex, uv[3])},
    };
    MatrixState saved = g_gl;
    set_active_target(dst);
    if (!dst && g_current) set_pixel_viewport(camera_pixel_rect(g_current));
    g_gl.view = Matrix4::identity();
    g_gl.world = Matrix4::identity();
    g_gl.proj = Matrix4::ortho(0, 1, 0, 1, -1, 100);
    touch_gl();
    Props p{&bound, &mat->props, mat->shader->data.get()};
    draw_immediate_raw(verts, 6, uint32_t(sizeof(TapVertex)), attribs, int(sizeof(attribs) / sizeof(attribs[0])),
                       gfx::Topology::Triangles, *mat->shader->data, -1, p, mat->keywords, Matrix4::identity());
    g_gl = saved;
    touch_gl();
}

void queue_mesh(Mesh* mesh, int submesh, const Matrix4& matrix, Material* mat, int layer, Camera* cam,
                const MaterialPropertyBlock* props) {
    render_counters().draw_mesh++;
    if (!mesh || mesh->is_destroyed() || !mat || mat->is_destroyed()) return;
    if (cam && cam->is_destroyed()) return;
    Queued q{};
    q.mesh = mesh;
    q.submesh = submesh;
    q.matrix = matrix;
    q.material = mat;
    q.layer = layer;
    q.camera = cam;
    q.has_props = props != nullptr;
    q.order = g_queue_order++;
    if (props) q.props = props->props;
    g_queue.push_back(std::move(q));
}

void discard_frame_queue() {
    g_queue.erase(std::remove_if(g_queue.begin(), g_queue.end(), [](const Queued& q) { return q.camera == nullptr; }),
                  g_queue.end());
}

namespace {

void fill_quad_props(const QuadPush& q, PropertySheet& props) {
    if (q.texture) props.set_texture(builtins().main_tex, q.texture);
    if (q.color_prop >= 0) props.set_vector(q.color_prop, q.color);
    if (q.vec_prop >= 0) props.set_vector(q.vec_prop, q.vec);
}

struct QuadPackPlan {
    Texture2D* stand_in = nullptr;
    int page = -1;
    float ku = 1.0f, kv = 1.0f;
    gfx::Sampler sampler;
    bool independent = false;
};

// Checks whether a material's camera passes may redirect `stand_in` to a texture pack page,
// and maps the quad's UV rect to its page and exact torus scale.
QuadPackPlan resolve_quad_pack(const QuadPush& q, const PropertySheet& override_props, int pass_index) {
    QuadPackPlan plan;
    if (!texture_pack::active() || !device() || !q.material || q.material->is_destroyed() || !q.material->shader ||
        q.material->shader->is_destroyed() || !q.material->shader->data)
        return plan;
    if (!q.texture || q.texture->is_destroyed() || !texture_pack::is_stand_in(q.texture)) return plan;
    auto* stand_in = static_cast<Texture2D*>(q.texture);
    const ShaderData& sd = *q.material->shader->data;
    const SubShader* sub = sd.active();
    if (!sub) return plan;
    Props p{&override_props, &q.material->props, &sd, nullptr};
    bool reads = false, to_page = true, other = false, independent = true;
    for (size_t i = 0; i < sub->passes.size(); i++) {
        const ShaderPass& pass = sub->passes[i];
        if (pass_index >= 0 ? int(i) != pass_index : !pass_drawn_by_camera(pass)) continue;
        const ProgramVariant *vs, *ps;
        if (!drawable(pass, sd, q.material->keywords, vs, ps)) continue;
        const PassUse use = pass_use(vs, ps, q.texture, p);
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
    if (!reads) return plan;
    plan.stand_in = stand_in;
    if (other) {
        texture_pack::count(texture_pack::Outcome::DecodedPass, stand_in);
        return plan;
    }
    if (to_page) {
        double u0 = q.uv[0][0], u1 = q.uv[0][0], v0 = q.uv[0][1], v1 = q.uv[0][1];
        for (int k = 1; k < 4; k++) {
            u0 = std::min<double>(u0, q.uv[k][0]);
            u1 = std::max<double>(u1, q.uv[k][0]);
            v0 = std::min<double>(v0, q.uv[k][1]);
            v1 = std::max<double>(v1, q.uv[k][1]);
        }
        texture_pack::QuadMap qm;
        const texture_pack::MapResult r = texture_pack::map_uv_rect(stand_in, u0, v0, u1, v1, stand_in->sampler(), qm);
        if (r == texture_pack::MapResult::Mapped) {
            plan.page = qm.page;
            plan.ku = qm.ku;
            plan.kv = qm.kv;
            plan.sampler = qm.sampler;
            return plan;
        }
        if (independent) {
            plan.independent = true;
            texture_pack::count(texture_pack::Outcome::Independent, stand_in);
            return plan;
        }
        texture_pack::count(r == texture_pack::MapResult::NoFrame ? texture_pack::Outcome::DecodedNoFrame
                                                                  : texture_pack::Outcome::DecodedUnsupported,
                            stand_in);
        return plan;
    }
    if (independent) {
        plan.independent = true;
        texture_pack::count(texture_pack::Outcome::Independent, stand_in);
        return plan;
    }
    texture_pack::count(texture_pack::Outcome::DecodedPass, stand_in);
    return plan;
}

bool same_f4(const float a[4], const float b[4]) { return std::memcmp(a, b, 16) == 0; }

}  // namespace

void quad_batch_push(const QuadPush& q) {
    if (!q.material || q.material->is_destroyed()) return;
    g_staged_quads.push_back(StagedQuad{q, g_queue_order});
}

void quad_batch_discard() { g_staged_quads.clear(); }

void quad_batch_flush(Camera* camera) {
    if (g_staged_quads.empty()) return;
    auto data = std::make_shared<QuadBatchData>();
    data->vertices.reserve(g_staged_quads.size() * 4);
    data->indices.reserve(g_staged_quads.size() * 6);

    struct RunMeta {
        QuadPush first;
        uint64_t queue_seq = 0;
        QuadPackPlan plan;
        uint32_t first_vert = 0, vert_count = 0;
        uint32_t first_idx = 0, idx_count = 0;
    };
    std::vector<RunMeta> runs;
    runs.reserve(32);

    PropertySheet scratch_props;
    for (const StagedQuad& sq : g_staged_quads) {
        QuadPush q = sq.q;
        if (!q.material || q.material->is_destroyed()) continue;
        if (q.texture && q.texture->is_destroyed()) q.texture = nullptr;
        scratch_props.clear();
        fill_quad_props(q, scratch_props);
        const QuadPackPlan plan = resolve_quad_pack(q, scratch_props, -1);

        const bool merge =
            !runs.empty() && runs.back().queue_seq == sq.queue_seq && runs.back().first.material == q.material &&
            runs.back().first.texture == q.texture && runs.back().plan.page == plan.page &&
            runs.back().plan.independent == plan.independent && runs.back().first.color_prop == q.color_prop &&
            runs.back().first.vec_prop == q.vec_prop &&
            (q.color_prop < 0 || same_f4(runs.back().first.color, q.color)) &&
            (q.vec_prop < 0 || same_f4(runs.back().first.vec, q.vec)) && runs.back().vert_count + 4 <= 65535;
        if (!merge) {
            RunMeta rm;
            rm.first = q;
            rm.queue_seq = sq.queue_seq;
            rm.plan = plan;
            rm.first_vert = uint32_t(data->vertices.size());
            rm.first_idx = uint32_t(data->indices.size());
            runs.push_back(rm);
        }
        RunMeta& cur = runs.back();
        const uint16_t base = uint16_t(cur.vert_count);
        for (int k = 0; k < 4; k++) {
            data->vertices.push_back(QuadVertex{
                {q.pos[k][0], q.pos[k][1], q.z},
                {q.uv[k][0] * plan.ku, q.uv[k][1] * plan.kv},
            });
        }
        const uint16_t tris[6] = {uint16_t(base),     uint16_t(base + 1), uint16_t(base + 2),
                                  uint16_t(base + 2), uint16_t(base + 1), uint16_t(base + 3)};
        data->indices.insert(data->indices.end(), tris, tris + 6);
        cur.vert_count += 4;
        cur.idx_count += 6;
    }

    const uint64_t quad_count = g_staged_quads.size();
    g_staged_quads.clear();

    for (const RunMeta& rm : runs) {
        Queued entry{};
        entry.mesh = nullptr;
        entry.submesh = 0;
        entry.matrix = Matrix4::identity();
        entry.material = rm.first.material;
        entry.layer = 0;
        entry.camera = camera;
        fill_quad_props(rm.first, entry.props);
        entry.has_props = true;
        entry.order = g_queue_order++;
        entry.quad_data = data;
        entry.quad_first_vert = rm.first_vert;
        entry.quad_vert_count = rm.vert_count;
        entry.quad_first_idx = rm.first_idx;
        entry.quad_idx_count = rm.idx_count;
        entry.quad_sort_z = rm.first.z;
        entry.quad_page = rm.plan.page;
        entry.quad_ku = rm.plan.ku;
        entry.quad_kv = rm.plan.kv;
        entry.quad_sampler = rm.plan.sampler;
        entry.quad_independent = rm.plan.independent;
        entry.quad_stand_in = rm.plan.stand_in;
        g_queue.push_back(std::move(entry));
    }
    render_counters().draw_mesh += runs.size();
    render_counters().batches += runs.size();
    render_counters().batched_draws += quad_count;
}

void quad_batch_draw_now(RenderTexture* target, float half_w, float half_h, const QuadPush& q) {
    if (!target || target->is_destroyed() || !q.material || q.material->is_destroyed() || !q.material->shader ||
        q.material->shader->is_destroyed() || !q.material->shader->data || !device())
        return;
    PropertySheet override_props;
    fill_quad_props(q, override_props);
    const QuadPackPlan plan = resolve_quad_pack(q, override_props, 0);
    Item it;
    it.stand_in = plan.stand_in;
    if (plan.page >= 0 || plan.independent) {
        it.sub.prop = builtins().main_tex;
        it.sub.page = plan.page;
        it.sub.sampler = plan.sampler;
        it.sub.independent = plan.independent;
    }
    if (it.sub.page >= 0) acquire_item(it, nullptr);
    const bool using_page = plan.page >= 0 && it.sub.page >= 0 && it.sub.gpu != nullptr;
    const float ku = using_page ? plan.ku : 1.0f, kv = using_page ? plan.kv : 1.0f;

    auto vert = [&](int k) -> ImmVertex {
        return ImmVertex{{q.pos[k][0], q.pos[k][1], 0.0f}, {q.uv[k][0] * ku, q.uv[k][1] * kv, 0.0f}, {1, 1, 1, 1}};
    };
    const std::vector<ImmVertex> tris = {vert(0), vert(1), vert(2), vert(2), vert(1), vert(3)};

    RenderTexture* saved_active = g_active;
    MatrixState saved_gl = g_gl;
    set_active_target(target);
    gl_load_pixel_matrix(-half_w, half_w, -half_h, half_h);
    Props p{&override_props, &q.material->props, q.material->shader->data.get(), it.sub.prop >= 0 ? &it.sub : nullptr};
    draw_immediate(tris, gfx::Topology::Triangles, *q.material->shader->data, 0, p, q.material->keywords,
                   Matrix4::identity());
    g_gl = saved_gl;
    touch_gl();
    set_active_target(saved_active);
    release_item(it);
    render_counters().draw_mesh_now++;
}

// --- GL --------------------------------------------------------------------------------------

void gl_push_matrix() { g_gl_stack.push_back(g_gl); }

void gl_pop_matrix() {
    if (g_gl_stack.empty()) return;
    g_gl = g_gl_stack.back();
    g_gl_stack.pop_back();
    touch_gl();
}

void gl_load_pixel_matrix(float left, float right, float bottom, float top) {
    g_gl.proj = Matrix4::ortho(left, right, bottom, top, -1, 100);
    g_gl.view = Matrix4::identity();
    g_gl.world = Matrix4::identity();
    touch_gl();
}

void gl_load_ortho() {
    g_gl.proj = Matrix4::ortho(0, 1, 0, 1, -1, 100);
    g_gl.view = Matrix4::identity();
    g_gl.world = Matrix4::identity();
    touch_gl();
}

void gl_load_identity() {
    g_gl.view = Matrix4::identity();
    g_gl.world = Matrix4::identity();
    touch_gl();
}

void gl_clear(bool depth, bool color, const Color& c, float z) {
    gfx::Device* dev = device();
    if (!dev) return;
    bind_device_target(g_active);
    const float rgba[4] = {c.r, c.g, c.b, c.a};
    dev->clear(color, rgba, depth, 1.0f - z, depth, 0);
}

void gl_begin(int mode) {
    g_imm.clear();
    g_imm_mode = mode;
}

void gl_vertex(float x, float y, float z) {
    ImmVertex v = g_imm_current;
    v.pos[0] = x;
    v.pos[1] = y;
    v.pos[2] = z;
    g_imm.push_back(v);
}

void gl_texcoord(float x, float y, float z) {
    g_imm_current.uv[0] = x;
    g_imm_current.uv[1] = y;
    g_imm_current.uv[2] = z;
}

void gl_color(const Color& c) {
    g_imm_current.color[0] = c.r;
    g_imm_current.color[1] = c.g;
    g_imm_current.color[2] = c.b;
    g_imm_current.color[3] = c.a;
}

void gl_end() {
    if (g_imm_mode < 0 || !g_pass.valid) {
        g_imm.clear();
        g_imm_mode = -1;
        return;
    }
    // Lists draw straight from g_imm; quads and strips are expanded into `out` first.
    std::vector<ImmVertex> out;
    const std::vector<ImmVertex>* tris = &g_imm;
    gfx::Topology topo = gfx::Topology::Triangles;
    switch (g_imm_mode) {
        case 7:  // QUADS
            for (size_t i = 0; i + 3 < g_imm.size(); i += 4)
                for (size_t k : {0, 1, 2, 0, 2, 3}) out.push_back(g_imm[i + k]);
            tris = &out;
            break;
        case 5:  // TRIANGLE_STRIP
            for (size_t i = 0; i + 2 < g_imm.size(); i++) {
                if (i & 1) {
                    out.push_back(g_imm[i + 1]);
                    out.push_back(g_imm[i]);
                } else {
                    out.push_back(g_imm[i]);
                    out.push_back(g_imm[i + 1]);
                }
                out.push_back(g_imm[i + 2]);
            }
            tris = &out;
            break;
        case 1: topo = gfx::Topology::Lines; break;
        case 2: topo = gfx::Topology::LineStrip; break;
        default: break;  // TRIANGLES
    }
    bind_device_target(g_active);
    Props p{nullptr, &g_pass.props, g_pass.shader.get()};
    draw_immediate(*tris, topo, *g_pass.shader, g_pass.pass, p, g_pass.keywords, g_gl.world);
    g_imm.clear();
    g_imm_mode = -1;
}

// --- read-back and temporaries -----------------------------------------------------------------

bool read_back(RenderTexture* rt, int x, int y, int w, int h, std::vector<uint8_t>& rgba) {
    gfx::Device* dev = device();
    if (!dev) return false;
    if (rt) {
        if (!rt->gpu()) return false;
        return dev->read_pixels(rt->color.get(), x, y, w, h, rgba);
    }
    int bw, bh;
    dev->backbuffer_size(bw, bh);
    std::vector<uint8_t> top_first;
    if (!dev->read_pixels(nullptr, x, bh - y - h, w, h, top_first)) return false;
    rgba.resize(top_first.size());
    size_t row = size_t(w) * 4;
    for (int r = 0; r < h; r++) std::memcpy(&rgba[size_t(r) * row], &top_first[size_t(h - 1 - r) * row], row);
    return true;
}

RenderTexture* get_temporary(int w, int h, int32_t color_format, int32_t depth_format, int msaa, int mips, uint32_t flags,
                             int dimension, int volume_depth) {
    ensure_temp_rt_reclaim_installed();
    for (RenderTexture* rt : g_temporaries) {
        if (rt->temporary_in_use || rt->width != w || rt->height != h || rt->color_format != color_format ||
            rt->depth_format != depth_format || rt->msaa != msaa || rt->dimension != dimension ||
            rt->volume_depth != volume_depth || rt->creation_flags != flags)
            continue;
        rt->temporary_in_use = true;
        rt->temporary_last_used = g_frame;
        return rt;
    }
    auto* rt = new RenderTexture();
    rt->name = "TempBuffer " + std::to_string(g_temporaries.size() + 1) + " " + std::to_string(w) + "x" + std::to_string(h);
    rt->width = w;
    rt->height = h;
    bump_texture_state_generation();
    rt->color_format = color_format;
    rt->depth_format = depth_format;
    rt->msaa = msaa;
    rt->mip_count = mips;
    rt->use_mipmap = (flags & 1u) != 0;
    rt->creation_flags = flags;
    rt->dimension = dimension;
    rt->volume_depth = volume_depth;
    rt->srgb = fmt::is_srgb(color_format);
    rt->temporary = true;
    rt->temporary_in_use = true;
    rt->temporary_last_used = g_frame;
    rt->managed_class = render_classes().render_texture;
    g_temporaries.push_back(rt);
    return rt;
}

void release_temporary(RenderTexture* rt) {
    if (!rt || !rt->temporary) return;
    if (rt->depth) {
        if (gfx::Device* dev = gfx::existing_device()) dev->discard_depth_stencil(rt->depth.get());
    }
    rt->temporary_in_use = false;
    rt->temporary_last_used = g_frame;
}

void forget_temporary(RenderTexture* rt) {
    if (!rt) return;
    g_temporaries.erase(std::remove(g_temporaries.begin(), g_temporaries.end(), rt), g_temporaries.end());
}

size_t idle_temporary_color_bytes() {
    size_t total = 0;
    for (const RenderTexture* rt : g_temporaries)
        if (rt && !rt->temporary_in_use && rt->created()) total += temp_rt_color_bytes(rt);
    return total;
}

void set_temp_rt_budget_for_test(size_t bytes) { g_temp_rt_budget_override = bytes; }

size_t reclaim_idle_temporaries(size_t bytes_needed) {
    std::vector<RenderTexture*> idle;
    for (RenderTexture* rt : g_temporaries)
        if (rt && !rt->temporary_in_use && rt->created()) idle.push_back(rt);
    if (idle.empty()) return 0;
    std::stable_sort(idle.begin(), idle.end(), [](const RenderTexture* a, const RenderTexture* b) {
        return a->temporary_last_used < b->temporary_last_used;
    });
    size_t freed = 0;
    for (RenderTexture* rt : idle) {
        const size_t b = temp_rt_color_bytes(rt);
        rt->release();
        freed += b;
        if (bytes_needed > 0 && freed >= bytes_needed) break;
    }
    return freed;
}

void prewarm_postfx_temporary_rt() {
    if (!shader_prewarm_postfx_enabled()) return;
    gfx::Device* dev = device();
    if (!dev) return;
    int bw = 0, bh = 0;
    dev->backbuffer_size(bw, bh);
    if (bw <= 0 || bh <= 0) return;
    // Find a live screen camera to match the exact format camera rendering will request when post-FX activates.
    Camera* screen_cam = nullptr;
    for (Object* o : objects_of_class_raw(ClassID::Camera)) {
        auto* cam = static_cast<Camera*>(o);
        if (!cam || cam->is_destroyed() || cam->target_texture) continue;
        screen_cam = cam;
        if (cam->enabled && cam->game_object && cam->game_object->active_in_hierarchy()) break;
    }
    if (!screen_cam) return;
    const int32_t fmt = camera_effect_format(screen_cam, dev);
    gfx::TextureDesc est_desc;
    est_desc.width = bw;
    est_desc.height = bh;
    est_desc.format = dev->hdr_targets() ? fmt::to_device(fmt) : gfx::Format::RGBA8;
    if (est_desc.format == gfx::Format::Unknown) est_desc.format = gfx::Format::RGBA8;
    est_desc.render_target = true;
    if (!dev->can_prewarm_textures(dev->texture_memory_for(est_desc), false)) return;
    RenderTexture* rt = get_temporary(bw, bh, fmt, fmt::D24_UNorm_S8_UInt, 1, 1, 0, 2, 1);
    if (!rt) return;
    const bool was_created = rt->created();
    if (!was_created && rt->create_on(dev, /*fast_memory_only=*/true, /*no_reclaim=*/true)) {
        RLOG("render", "prewarmed post-process temporary RT %dx%d (%.2f MiB color)", bw, bh,
             double(temp_rt_color_bytes(rt)) / (1024.0 * 1024.0));
    }
    release_temporary(rt);
}

// Queued draws outlive the frame they were queued in (a camera's own items wait for that camera,
// items queued after rendering wait for the next frame), so before the graveyard frees anything
// (core/object.h) the queue lets go of destroyed cameras, meshes and materials.
void drop_destroyed_references() {
    g_queue.erase(std::remove_if(g_queue.begin(), g_queue.end(),
                                 [](const Queued& q) {
                                     return (q.camera && q.camera->is_destroyed()) || !q.material ||
                                            q.material->is_destroyed() ||
                                            (!q.quad_data && (!q.mesh || q.mesh->is_destroyed()));
                                 }),
                  g_queue.end());
    for (Queued& q : g_queue)
        if (q.quad_stand_in && q.quad_stand_in->is_destroyed()) q.quad_stand_in = nullptr;
    g_staged_quads.erase(std::remove_if(g_staged_quads.begin(), g_staged_quads.end(),
                                        [](const StagedQuad& sq) {
                                            return !sq.q.material || sq.q.material->is_destroyed();
                                        }),
                         g_staged_quads.end());
    for (StagedQuad& sq : g_staged_quads)
        if (sq.q.texture && sq.q.texture->is_destroyed()) sq.q.texture = nullptr;
    for (Object* o : objects_of_class_raw(ClassID::Canvas)) {
        auto* c = static_cast<Canvas*>(o);
        if (c->world_camera && c->world_camera->is_destroyed()) c->world_camera = nullptr;
    }
}

namespace {
const bool g_flush_hooked = (set_graveyard_flush_hook(&drop_destroyed_references), true);
}  // namespace

void set_render_matrices(const Matrix4& view, const Matrix4& proj, const Matrix4& world) {
    g_gl.view = view;
    g_gl.proj = proj;
    g_gl.world = world;
    touch_gl();
}

void get_render_matrices(Matrix4& view, Matrix4& proj, Matrix4& world) {
    view = g_gl.view;
    proj = g_gl.proj;
    world = g_gl.world;
}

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

bool draw_batching_enabled() { return batching_enabled(); }

bool is_cpu_exact_matrix(const Matrix4& m) { return cpu_exact_matrix(m); }

bool is_cpu_affine_matrix(const Matrix4& m) { return cpu_affine_matrix(m); }

namespace {

// Logs, once per shader, a ForwardBase pass drawn lit and what its programs read.
void note_lit_shader(const ShaderData& sd, const ShaderPass& pass, uint8_t reads) {
    static std::unordered_map<const ShaderData*, bool> seen;
    if (!seen.emplace(&sd, true).second) return;
    RLOG("light", "%s: pass '%s' is lit (reads%s%s%s%s%s%s)", sd.name.c_str(), pass.name.c_str(),
         (reads & 1) ? " light uniforms" : "", (reads & 2) ? " ambient SH" : "", (reads & 4) ? " light textures" : "",
         (reads & 8) ? " ambient colours" : "", (reads & 0x0f) ? "" : " no light input",
         (reads & kHasAddPass) ? "; has ForwardAdd" : "");
}

// A lit material's draws merge only when lighting can't change them for this camera (no light, and no non-zero
// ambient its programs read): then each renderer is drawn exactly as an unlit one. Otherwise every renderer has its
// own lights and is drawn on its own.
bool lit_batches_now(const Material::PassCache& pc) { return !pc.lit_base || !lighting_matters(pc.light_reads); }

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
    const bool hit = pc.shader_id == mat->shader->instance_id && pc.sd == &sd && pc.sub == sub && pc.dev == dev &&
                     pc.global_kw_gen == ggen && pc.mat_kw_ver == mat->keywords_version &&
                     pc.mat_kw_count == mat->keywords.size() && pc.camera_pass_only == camera_pass_only &&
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
                if (pp.vs && !pp.vs->inputs.empty()) {
                    uint16_t mask = 0u;
                    bool known = true;
                    for (const gfx::ProgramInput& in : pp.vs->inputs) {
                        switch (in.semantic) {
                            case gfx::Semantic::Position: mask |= uint16_t(1u << 0); break;
                            case gfx::Semantic::Normal: mask |= uint16_t(1u << 1); break;
                            case gfx::Semantic::Tangent: mask |= uint16_t(1u << 2); break;
                            case gfx::Semantic::Color: mask |= uint16_t(1u << 3); break;
                            case gfx::Semantic::TexCoord:
                                if (in.index < 8) mask |= uint16_t(1u << (4 + in.index));
                                else known = false;
                                break;
                            case gfx::Semantic::BlendWeight: mask |= uint16_t(1u << 12); break;
                            case gfx::Semantic::BlendIndices: mask |= uint16_t(1u << 13); break;
                            default: known = false; break;
                        }
                        if (!known) break;
                    }
                    pc.vs_channel_mask = known ? mask : 0xffffu;
                }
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

bool upload_transient_bytes(gfx::BufferKind kind, const void* data, size_t bytes,
                            gfx::Buffer*& out_buf, uint32_t& out_offset) {
    if (!data || !bytes) return false;
    const size_t off = ring_write(kind, data, bytes);
    if (off == SIZE_MAX) return false;
    out_buf = g_ring[int(kind)].buf.get();
    out_offset = uint32_t(off);
    return out_buf != nullptr;
}

bool upload_transient_constant_color(const Color& color, gfx::Buffer*& out_buf, uint32_t& out_offset) {
    struct Entry {
        Color color;
        uint32_t offset = 0;
    };
    constexpr int kCap = 8;
    static Entry entries[kCap];
    static int count = 0;
    static int next = 0;
    static int cached_frame = -1;
    static uint64_t cached_gen = 0;

    const Ring& vr = g_ring[int(gfx::BufferKind::Vertex)];
    gfx::Buffer* cur_buf = vr.buf.get();
    const uint64_t cur_gen = vr.buffer_gen;
    if (cached_frame == g_frame && cur_buf && cached_gen != 0 && cached_gen == cur_gen) {
        for (int i = 0; i < count; ++i) {
            if (std::memcmp(&entries[i].color, &color, sizeof(Color)) == 0) {
                out_buf = cur_buf;
                out_offset = entries[i].offset;
                return true;
            }
        }
    } else {
        count = 0;
        next = 0;
        cached_frame = g_frame;
        cached_gen = cur_buf ? cur_gen : 0;
    }

    const size_t off = ring_write(gfx::BufferKind::Vertex, &color, sizeof(Color));
    if (off == SIZE_MAX) return false;
    cur_buf = vr.buf.get();
    const uint64_t new_gen = vr.buffer_gen;
    if (!cur_buf) return false;
    if (cached_gen != new_gen) {
        count = 0;
        next = 0;
        cached_gen = new_gen;
    }
    entries[next] = {color, uint32_t(off)};
    next = (next + 1) % kCap;
    if (count < kCap) ++count;
    out_buf = cur_buf;
    out_offset = uint32_t(off);
    return true;
}

bool submit_transient_draw(const TransientDraw& draw) {
    gfx::Device* dev = device();
    if (!dev || !draw.material || draw.material->is_destroyed() || !draw.material->shader ||
        draw.material->shader->is_destroyed() || !draw.material->shader->data)
        return false;
    if (!draw.streams || draw.stream_count <= 0 || draw.index_count == 0) return false;
    const ShaderData& sd = *draw.material->shader->data;
    const SubShader* sub = sd.active();
    if (!sub) return false;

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
        gfx::Stage stage = gfx::Stage::Vertex;
        int slot = -1;
        uint64_t version = 0;
        std::vector<uint8_t> bytes;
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
        enum Kind : uint8_t { SpriteMain, MatProp, Global, DefaultOnly, LightTex0, LightTexB0 } kind = DefaultOnly;
        gfx::Stage stage = gfx::Stage::Fragment;
        int slot = 0;
        int sampler_slot = -1;
        int32_t mat_idx = -1;
        int32_t prop = -1;
        gfx::Texture* default_gpu = nullptr;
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
        bool present = false;
        bool is_tex = false;
        int32_t tex_instance_id = 0;
        uint32_t tex_st_bits[4]{};
        PropValue value;
    };
    struct ParamEntry {
        int32_t prop = -1;  // cp.prop (when derived_kind == 0) or cp.derived_base (when derived_kind != 0)
        uint16_t cb_idx = 0;
        uint8_t derived_kind = 0;
        const CBParam* cp = nullptr;
    };

    bool reads_prop(int32_t id) const {
        return std::binary_search(read_props.begin(), read_props.end(), id);
    }
    bool reads_state_prop(int32_t id) const {
        return std::binary_search(state_props.begin(), state_props.end(), id);
    }

    uint64_t mat_layout_ver = 0;
    uint64_t mat_props_ver = 0;
    uint64_t global_props_ver = 0;
    uint64_t last_cam_ver = 0;
    uint64_t last_draw_cam_ver = 0;
    float last_cam_near = 0.0f;
    float last_cam_far = 0.0f;
    float last_cam_ortho_size = 0.0f;
    bool last_cam_ortho = false;
    bool reads_cam_clip_params = false;
    bool reads_cam_pos = false;
    bool last_world_identity = false;
    bool has_time_stamp = false;
    uint32_t last_time_bits = 0;
    uint32_t last_dt_bits = 0;
    uint16_t vs_cb_count = 0;
    uint16_t vs_texel_count = 0;
    uint16_t vs_tex_count = 0;
    uint16_t vs_smp_count = 0;

    gfx::PipelineState base_state{};
    std::vector<StageCB> cbs;
    std::vector<EnvPatch> per_cam_env_patches;
    std::vector<EnvPatch> per_time_env_patches;
    std::vector<EnvPatch> per_draw_env_patches;
    std::vector<EnvPatch> per_light_patches;  // lit plans: the light uniforms, rewritten when the light block changes
    uint64_t last_light_ver = ~uint64_t(0);
    std::vector<MatPatch> mat_patches;
    std::vector<MatPatch> mat_st_patches;
    std::vector<TexelPatch> texel_patches;
    std::vector<TexPlan> textures;
    std::vector<InlineSmp> inline_samplers;
    std::vector<MatStateDep> mat_state_deps;
    std::vector<GlobalDep> global_deps;
    std::vector<int32_t> read_props;
    std::vector<int32_t> state_props;
    std::vector<ParamEntry> param_index;
};

void Material::PassDrawPlanDeleter::operator()(Material::PassDrawPlan* p) const { delete p; }

namespace {

bool draw_plan_enabled() {
    static const bool on = []() {
        const char* v = std::getenv("RADICAL_DRAW_PLAN");
        return !(v && v[0] == '0' && v[1] == '\0');
    }();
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

bool prop_value_equal(const PropValue& a, const PropValue& b);

void plan_record_global_dep(Material::PassDrawPlan& plan, int32_t prop_id) {
    if (prop_id < 0) return;
    for (const auto& existing : plan.global_deps) {
        if (existing.prop == prop_id) return;
    }
    Material::PassDrawPlan::GlobalDep dep;
    dep.prop = prop_id;
    if (const PropValue* gv = global_properties().find(prop_id)) {
        dep.present = true;
        if (gv->type() == PropValue::Type::Texture) {
            dep.is_tex = true;
            Texture* t = gv->texture();
            dep.tex_instance_id = (t && !t->is_destroyed()) ? t->instance_id : 0;
            float st[4];
            gv->copy_st(st);
            std::memcpy(dep.tex_st_bits, st, sizeof(dep.tex_st_bits));
        } else {
            dep.value = *gv;
        }
    } else {
        dep.present = false;
    }
    plan.global_deps.push_back(std::move(dep));
}

bool plan_global_deps_match(const Material::PassDrawPlan& plan) {
    const PropertySheet& gp = global_properties();
    for (const auto& dep : plan.global_deps) {
        const PropValue* gv = gp.find(dep.prop);
        if (!dep.present) {
            if (gv != nullptr) return false;
        } else if (!gv) {
            return false;
        } else if (dep.is_tex) {
            if (gv->type() != PropValue::Type::Texture) return false;
            Texture* t = gv->texture();
            const int32_t cur_id = (t && !t->is_destroyed()) ? t->instance_id : 0;
            if (cur_id != dep.tex_instance_id) return false;
            float st[4];
            gv->copy_st(st);
            if (std::memcmp(st, dep.tex_st_bits, sizeof(dep.tex_st_bits)) != 0) return false;
        } else if (!prop_value_equal(*gv, dep.value)) {
            return false;
        }
    }
    return true;
}

enum class DrawPlanKind : uint8_t { Direct, PlainSprite, PlainParticle, PlainParticleTex };

void build_pass_draw_plan(Material::PassDrawPlan& plan, const Material* material, const ShaderData& sd,
                          const ShaderPass& pass, const ProgramVariant& vs, const ProgramVariant& ps,
                          DrawPlanKind kind, bool lit) {
    ensure_param_meta(vs);
    ensure_param_meta(ps);
    plan = Material::PassDrawPlan{};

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

    auto rec_read_prop = [&](int32_t pid) {
        if (pid >= 0) plan.read_props.push_back(pid);
    };

    auto add_stage = [&](gfx::Stage stage, const ProgramVariant& v) {
        for (const CBLayout& cb : v.cbs) {
            if (cb.slot < 0 || cb.size <= 0) continue;
            const uint16_t cb_idx = uint16_t(plan.cbs.size());
            Material::PassDrawPlan::StageCB out;
            out.stage = stage;
            out.slot = cb.slot;
            out.bytes.assign(size_t(cb.size), 0);
            uint8_t* dst = out.bytes.data();
            const size_t sz = out.bytes.size();

            for (const CBParam& cp : cb.params) {
                if (cp.offset < 0 || size_t(cp.offset) >= sz) continue;
                if (lit && cp.light_kind) {
                    plan.per_light_patches.push_back({cb_idx, &cp});
                    continue;
                }
                const uint8_t bk = cp.builtin_kind;
                if (bk != Builtins::None) {
                    if (bk == Builtins::WorldTransformParams) {
                        const float one_w[4] = {0.0f, 0.0f, 0.0f, 1.0f};
                        write_fast_vec(cp, one_w, dst, sz);
                    } else if (bk == Builtins::ColorSpaceDouble) {
                        const float two[4] = {2.0f, 2.0f, 2.0f, 2.0f};
                        write_fast_vec(cp, two, dst, sz);
                    } else if (bk == Builtins::ObjectToWorld || bk == Builtins::WorldToObject ||
                               bk == Builtins::MatrixMVP || bk == Builtins::MatrixMV || bk == Builtins::CameraPos) {
                        plan.per_draw_env_patches.push_back({cb_idx, &cp});
                        if (bk == Builtins::CameraPos) plan.reads_cam_pos = true;
                    } else if (bk == Builtins::Time || bk == Builtins::SinTime || bk == Builtins::CosTime ||
                               bk == Builtins::DeltaTime) {
                        plan.per_time_env_patches.push_back({cb_idx, &cp});
                    } else {
                        plan.per_cam_env_patches.push_back({cb_idx, &cp});
                        if (bk == Builtins::ProjectionParams || bk == Builtins::ZBufferParams ||
                            bk == Builtins::OrthoParams) {
                            plan.reads_cam_clip_params = true;
                        }
                    }
                    continue;
                }
                rec_read_prop(cp.prop);
                plan.param_index.push_back({cp.prop, cb_idx, Derived::None, &cp});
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
                        plan.mat_patches.push_back({cb_idx, uint32_t(mat_idx), &cp});
                    }
                    continue;
                }
                plan_record_global_dep(plan, cp.prop);
                if (const PropValue* gv = gprops.find(cp.prop)) {
                    write_prop_value_fast(cp, *gv, dst, sz);
                    continue;
                }
                const uint8_t dk = cp.derived_kind;
                if (dk != Derived::None) {
                    rec_read_prop(cp.derived_base);
                    plan.param_index.push_back({cp.derived_base, cb_idx, dk, &cp});
                    if ((plain_sprite && sids.is_override(cp.derived_base)) ||
                        (plain_particle && is_particle_override(cp.derived_base))) {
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
                    } else {
                        const size_t base_idx = mprops.find_index(cp.derived_base);
                        if (base_idx != SIZE_MAX) {
                            if (dk == Derived::ST) {
                                float st[4];
                                mall[base_idx].second.copy_st(st);
                                write_fast_vec(cp, st, dst, sz);
                                plan.mat_st_patches.push_back({cb_idx, uint32_t(base_idx), &cp});
                            } else if (dk == Derived::TexelSize) {
                                plan.texel_patches.push_back({cb_idx, int32_t(base_idx), cp.derived_base, false, -1, -1, &cp});
                            } else {
                                const float hdr[4] = {1.0f, 1.0f, 0.0f, 0.0f};
                                write_fast_vec(cp, hdr, dst, sz);
                            }
                        } else {
                            plan_record_global_dep(plan, cp.derived_base);
                            if (dk == Derived::ST) {
                                float st[4] = {1.0f, 1.0f, 0.0f, 0.0f};
                                if (const PropValue* bg = gprops.find(cp.derived_base)) bg->copy_st(st);
                                write_fast_vec(cp, st, dst, sz);
                            } else if (dk == Derived::TexelSize) {
                                plan.texel_patches.push_back({cb_idx, -1, cp.derived_base, false, -1, -1, &cp});
                            } else {
                                const float hdr[4] = {1.0f, 1.0f, 0.0f, 0.0f};
                                write_fast_vec(cp, hdr, dst, sz);
                            }
                        }
                    }
                }
            }
            out.version = next_cb_version();
            plan.cbs.push_back(std::move(out));
        }

        for (const TexBinding& tb : v.textures) {
            if (lit && tb.prop >= 0 && (tb.prop == light_ids().tex0 || tb.prop == light_ids().tex_b0)) {
                const auto k = tb.prop == light_ids().tex0 ? Material::PassDrawPlan::TexPlan::LightTex0
                                                           : Material::PassDrawPlan::TexPlan::LightTexB0;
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
            plan_record_global_dep(plan, tb.prop);
            const auto kind = gprops.find(tb.prop) ? Material::PassDrawPlan::TexPlan::Global
                                                   : Material::PassDrawPlan::TexPlan::DefaultOnly;
            plan.textures.push_back({kind, stage, tb.slot, tb.sampler_slot, -1, tb.prop, nullptr});
        }

        for (const InlineSampler& is : v.samplers) {
            gfx::Sampler s;
            const uint32_t filt = is.flags & 3;
            s.filter = filt == 0 ? gfx::Filter::Point : filt == 1 ? gfx::Filter::Bilinear : gfx::Filter::Trilinear;
            s.wrap_u = gfx::Wrap((is.flags >> 2) & 3);
            s.wrap_v = gfx::Wrap((is.flags >> 4) & 3);
            plan.inline_samplers.push_back({stage, is.slot, s});
        }
    };

    add_stage(gfx::Stage::Vertex, vs);
    plan.vs_cb_count = uint16_t(plan.cbs.size());
    plan.vs_texel_count = uint16_t(plan.texel_patches.size());
    plan.vs_tex_count = uint16_t(plan.textures.size());
    plan.vs_smp_count = uint16_t(plan.inline_samplers.size());
    add_stage(gfx::Stage::Fragment, ps);

    auto rec_state_prop = [&](const StateValue& sv) {
        if (sv.prop < 0) return;
        rec_read_prop(sv.prop);
        plan.state_props.push_back(sv.prop);
        if (plain_sprite && sids.is_override(sv.prop)) return;
        const size_t idx = mprops.find_index(sv.prop);
        if (idx != SIZE_MAX) {
            for (const auto& existing : plan.mat_state_deps) {
                if (existing.prop_idx == uint32_t(idx)) return;
            }
            plan.mat_state_deps.push_back({uint32_t(idx), mall[idx].second.as_float()});
            return;
        }
        plan_record_global_dep(plan, sv.prop);
    };
    const PassState& s = pass.state;
    rec_state_prop(s.src);
    rec_state_prop(s.dst);
    rec_state_prop(s.src_alpha);
    rec_state_prop(s.dst_alpha);
    rec_state_prop(s.op);
    rec_state_prop(s.op_alpha);
    rec_state_prop(s.col_mask);
    rec_state_prop(s.ztest);
    rec_state_prop(s.zwrite);
    rec_state_prop(s.cull);
    rec_state_prop(s.zclip);
    rec_state_prop(s.offset_factor);
    rec_state_prop(s.offset_units);
    if (s.has_stencil) {
        rec_state_prop(s.stencil_ref);
        rec_state_prop(s.stencil_read_mask);
        rec_state_prop(s.stencil_write_mask);
        auto rec_face = [&](const StencilOpState& face, const StencilOpState& base) {
            rec_state_prop(stencil_face_value(face.comp, base.comp, 8.0f));
            rec_state_prop(stencil_face_value(face.pass, base.pass, 0.0f));
            rec_state_prop(stencil_face_value(face.fail, base.fail, 0.0f));
            rec_state_prop(stencil_face_value(face.zfail, base.zfail, 0.0f));
        };
        rec_face(s.stencil_op_front, s.stencil_op);
        rec_face(s.stencil_op_back, s.stencil_op);
    }

    std::sort(plan.read_props.begin(), plan.read_props.end());
    plan.read_props.erase(std::unique(plan.read_props.begin(), plan.read_props.end()), plan.read_props.end());
    std::sort(plan.state_props.begin(), plan.state_props.end());
    plan.state_props.erase(std::unique(plan.state_props.begin(), plan.state_props.end()), plan.state_props.end());
    std::sort(plan.param_index.begin(), plan.param_index.end(),
              [](const Material::PassDrawPlan::ParamEntry& a, const Material::PassDrawPlan::ParamEntry& b) {
                  if (a.prop != b.prop) return a.prop < b.prop;
                  if (a.cb_idx != b.cb_idx) return a.cb_idx < b.cb_idx;
                  return a.derived_kind < b.derived_kind;
              });

    plan.base_state = resolve_state(pass.state, state_props, false);
    plan.mat_layout_ver = mprops.layout_version();
    plan.mat_props_ver = mprops.version();
    plan.global_props_ver = gprops.version();
}

Material::PassDrawPlan& ensure_and_update_pass_draw_plan(Material* material, const ShaderData& sd,
                                                         const ShaderPass& pass, Material::PassCache& pc,
                                                         DrawPlanKind kind, const Matrix4& world,
                                                         bool world_is_identity, const CamEnv*& out_cam) {
    const bool plain_sprite = (kind == DrawPlanKind::PlainSprite);
    auto& plan_ptr = (kind == DrawPlanKind::PlainSprite)        ? pc.plan_sprite
                     : (kind == DrawPlanKind::PlainParticle)    ? pc.plan_particle
                     : (kind == DrawPlanKind::PlainParticleTex) ? pc.plan_particle_tex
                                                                : pc.plan_direct;
    const uint64_t mat_lver = material->props.layout_version();
    const uint64_t gp_ver = global_properties().version();
    bool need_build = !plan_ptr || plan_ptr->mat_layout_ver != mat_lver;
    if (!need_build && plan_ptr->global_props_ver != gp_ver) {
        if (plan_global_deps_match(*plan_ptr)) {
            plan_ptr->global_props_ver = gp_ver;
        } else {
            need_build = true;
        }
    }
    if (need_build) {
        if (!plan_ptr) plan_ptr.reset(new Material::PassDrawPlan());
        build_pass_draw_plan(*plan_ptr, material, sd, pass, *pc.vs, *pc.ps, kind, pc.lit);
    }

    Material::PassDrawPlan& plan = *plan_ptr;
    const uint64_t mat_pver = material->props.version();
    if (plan.mat_props_ver != mat_pver) {
        const auto& mall = material->props.all();
        for (const auto& mp : plan.mat_patches) {
            auto& cb = plan.cbs[mp.cb_idx];
            write_prop_value_fast(*mp.cp, mall[mp.prop_idx].second, cb.bytes.data(), cb.bytes.size());
            cb.version = next_cb_version();
        }
        for (const auto& stp : plan.mat_st_patches) {
            auto& cb = plan.cbs[stp.cb_idx];
            float st[4];
            mall[stp.prop_idx].second.copy_st(st);
            write_fast_vec(*stp.cp, st, cb.bytes.data(), cb.bytes.size());
            cb.version = next_cb_version();
        }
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

    const CamEnv& cam = current_cam_env();
    out_cam = &cam;
    if (!plan.per_cam_env_patches.empty()) {
        bool cam_dirty = (plan.last_cam_ver != cam.gl_ver);
        if (!cam_dirty && plan.reads_cam_clip_params) {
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
            for (const auto& ep : plan.per_cam_env_patches) {
                auto& cb = plan.cbs[ep.cb_idx];
                write_builtin_param(ep.cp->builtin_kind, *ep.cp, world, cam, cb.bytes.data(), cb.bytes.size());
                cb.version = next_cb_version();
            }
            plan.last_cam_ver = cam.gl_ver;
            if (plan.reads_cam_clip_params) {
                plan.last_cam_near = cam.camera ? cam.camera->near_clip : 0.3f;
                plan.last_cam_far = cam.camera ? cam.camera->far_clip : 1000.0f;
                plan.last_cam_ortho_size = cam.camera ? cam.camera->orthographic_size : 1.0f;
                plan.last_cam_ortho = cam.camera ? cam.camera->orthographic : false;
            }
        }
    }

    if (!plan.per_time_env_patches.empty()) {
        const float t = shader_time();
        const float dt = player::state.delta_time;
        uint32_t tb = 0, dtb = 0;
        std::memcpy(&tb, &t, 4);
        std::memcpy(&dtb, &dt, 4);
        if (!plan.has_time_stamp || plan.last_time_bits != tb || plan.last_dt_bits != dtb) {
            for (const auto& ep : plan.per_time_env_patches) {
                auto& cb = plan.cbs[ep.cb_idx];
                write_builtin_param(ep.cp->builtin_kind, *ep.cp, world, cam, cb.bytes.data(), cb.bytes.size());
                cb.version = next_cb_version();
            }
            plan.has_time_stamp = true;
            plan.last_time_bits = tb;
            plan.last_dt_bits = dtb;
        }
    }

    if (!plan.per_draw_env_patches.empty()) {
        if (!(!plan.reads_cam_pos && world_is_identity && plan.last_world_identity &&
              plan.last_draw_cam_ver == cam.gl_ver)) {
            for (const auto& ep : plan.per_draw_env_patches) {
                auto& cb = plan.cbs[ep.cb_idx];
                write_builtin_param(ep.cp->builtin_kind, *ep.cp, world, cam, cb.bytes.data(), cb.bytes.size(),
                                    world_is_identity);
                cb.version = next_cb_version();
            }
            plan.last_world_identity = world_is_identity;
            plan.last_draw_cam_ver = cam.gl_ver;
        }
    }

    if (!plan.per_light_patches.empty()) {
        const LightBlock& lb = g_lit_block ? *g_lit_block : kNoLights;
        if (plan.last_light_ver != lb.version) {
            for (const auto& ep : plan.per_light_patches) {
                auto& cb = plan.cbs[ep.cb_idx];
                write_light_param(ep.cp->light_kind, *ep.cp, lb, cb.bytes.data(), cb.bytes.size());
                cb.version = next_cb_version();
            }
            plan.last_light_ver = lb.version;
        }
    }
    return plan;
}

// A lit plan's _LightTexture0 / _LightTextureB0, from the light block being drawn.
void bind_plan_light_texture(gfx::Device* dev, const ShaderData& sd, Material::PassDrawPlan::TexPlan& tp) {
    const LightBlock& lb = g_lit_block ? *g_lit_block : kNoLights;
    const bool b0 = tp.kind == Material::PassDrawPlan::TexPlan::LightTexB0;
    gfx::Texture* g = b0 ? lb.tex_b0 : lb.tex0;
    if (!g) {
        if (!tp.default_gpu) tp.default_gpu = default_for(&sd, tp.prop);
        g = tp.default_gpu;
    }
    dev->set_texture(tp.stage, tp.slot, g);
    if (tp.sampler_slot >= 0) dev->set_sampler(tp.stage, tp.sampler_slot, b0 ? lb.sampler_b0 : lb.sampler0);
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

void submit_pass_draw_plan_body(gfx::Device* dev, Material* material, const ShaderData& sd, const Material::PassCache& pc,
                                Material::PassDrawPlan& plan, const CamEnv& cam, Texture* sprite_main_tex,
                                const gfx::DrawCall& call) {
    const auto& mall = material->props.all();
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
                cb.version = next_cb_version();
                tp.last_w = iw;
                tp.last_h = ih;
            }
        }
        for (size_t i = cb_lo; i < cb_hi; ++i) {
            const auto& cb = plan.cbs[i];
            dev->set_constants_versioned(cb.stage, cb.slot, cb.bytes.data(), cb.bytes.size(), cb.version);
        }
        for (size_t i = tex_lo; i < tex_hi; ++i) {
            auto& tp = plan.textures[i];
            if (tp.kind == Material::PassDrawPlan::TexPlan::LightTex0 ||
                tp.kind == Material::PassDrawPlan::TexPlan::LightTexB0) {
                bind_plan_light_texture(dev, sd, tp);
                continue;
            }
            Texture* t = nullptr;
            switch (tp.kind) {
                case Material::PassDrawPlan::TexPlan::SpriteMain:
                    t = (sprite_main_tex && !sprite_main_tex->is_destroyed()) ? sprite_main_tex : nullptr;
                    break;
                case Material::PassDrawPlan::TexPlan::MatProp: {
                    Texture* bt = mall[size_t(tp.mat_idx)].second.texture();
                    t = (bt && !bt->is_destroyed()) ? bt : nullptr;
                    break;
                }
                case Material::PassDrawPlan::TexPlan::Global:
                    if (const PropValue* gv = global_properties().find(tp.prop)) {
                        Texture* bt = gv->texture();
                        t = (bt && !bt->is_destroyed()) ? bt : nullptr;
                    }
                    break;
                case Material::PassDrawPlan::TexPlan::DefaultOnly:
                case Material::PassDrawPlan::TexPlan::LightTex0:
                case Material::PassDrawPlan::TexPlan::LightTexB0:
                    break;
            }
            gfx::Texture* g = t ? t->gpu() : nullptr;
            if (!g) {
                if (!tp.default_gpu) tp.default_gpu = default_for(&sd, tp.prop);
                g = tp.default_gpu;
            }
            dev->set_texture(tp.stage, tp.slot, g);
            if (tp.sampler_slot >= 0) dev->set_sampler(tp.stage, tp.sampler_slot, t ? t->sampler() : gfx::Sampler());
        }
        for (size_t i = smp_lo; i < smp_hi; ++i) {
            const auto& is = plan.inline_samplers[i];
            dev->set_sampler(is.stage, is.slot, is.sampler);
        }
    };
    bind_stage(0, plan.vs_cb_count, 0, plan.vs_texel_count, 0, plan.vs_tex_count, 0, plan.vs_smp_count);
    bind_stage(plan.vs_cb_count, plan.cbs.size(), plan.vs_texel_count, plan.texel_patches.size(), plan.vs_tex_count,
               plan.textures.size(), plan.vs_smp_count, plan.inline_samplers.size());

    static gfx::DrawCall geometry;
    geometry.vs = pc.programs.vs;
    geometry.ps = pc.programs.ps;
    geometry.state = plan.base_state;
    geometry.state.front_ccw = cam.into_texture;
    if (g_stencil_override || g_reserved_stencil_bits) {
        apply_engine_stencil(geometry.state, g_stencil_override, g_reserved_stencil_bits);
    }
    geometry.attribs = call.attribs;
    geometry.attrib_count = call.attrib_count;
    const int sc = call.stream_count < 0 ? 0 : (call.stream_count > 16 ? 16 : call.stream_count);
    geometry.stream_count = sc;
    for (int i = 0; i < sc; ++i) geometry.streams[i] = call.streams[i];
    geometry.index_buffer = call.index_buffer;
    geometry.index32 = call.index32;
    geometry.topology = call.topology;
    geometry.index_count = call.index_count;
    geometry.first_index = call.first_index;
    geometry.base_vertex = call.base_vertex;
    dev->draw(geometry);
}

void execute_pass_draw_plan(gfx::Device* dev, Material* material, const ShaderData& sd, const ShaderPass& pass,
                            Material::PassCache& pc, DrawPlanKind kind, Texture* sprite_main_tex, const Matrix4& world,
                            const gfx::DrawCall& call, bool world_is_identity = false) {
    const CamEnv* cam_ptr = nullptr;
    Material::PassDrawPlan& plan =
        ensure_and_update_pass_draw_plan(material, sd, pass, pc, kind, world, world_is_identity, cam_ptr);
    submit_pass_draw_plan_body(dev, material, sd, pc, plan, *cam_ptr, sprite_main_tex, call);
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
                                                  const gfx::DrawCall& call, bool world_is_identity) {
    const CamEnv* cam_ptr = nullptr;
    Material::PassDrawPlan& plan = ensure_and_update_pass_draw_plan(
        material, sd, pass, pc, DrawPlanKind::PlainSprite, world, world_is_identity, cam_ptr);
    const CamEnv& cam = *cam_ptr;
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
        submit_pass_draw_plan_body(dev, material, sd, pc, plan, cam, main_tex, call);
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

    const auto& pidx = plan.param_index;
    for (size_t oi = 0; oi < ovr_count; ++oi) {
        const ActiveOvr& o = ovrs[oi];
        auto it = std::lower_bound(pidx.begin(), pidx.end(), o.prop,
                                   [](const Material::PassDrawPlan::ParamEntry& e, int32_t p) { return e.prop < p; });
        for (; it != pidx.end() && it->prop == o.prop; ++it) {
            if (it->derived_kind != Derived::None && find_ovr(it->cp->prop) != nullptr) continue;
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
                cb.version = next_cb_version();
                tp.last_w = iw;
                tp.last_h = ih;
            }
        }
        for (size_t i = cb_lo; i < cb_hi; ++i) {
            const auto& cb = plan.cbs[i];
            if (!is_cb_dirty(i)) {
                dev->set_constants_versioned(cb.stage, cb.slot, cb.bytes.data(), cb.bytes.size(), cb.version);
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
            dev->set_constants(cb.stage, cb.slot, dst, sz);
        }
        for (size_t i = tex_lo; i < tex_hi; ++i) {
            auto& tp = plan.textures[i];
            if (tp.kind == Material::PassDrawPlan::TexPlan::LightTex0 ||
                tp.kind == Material::PassDrawPlan::TexPlan::LightTexB0) {
                bind_plan_light_texture(dev, sd, tp);
                continue;
            }
            Texture* t = nullptr;
            if (const ActiveOvr* o = find_ovr(tp.prop)) {
                Texture* bt = o->pv ? o->pv->texture() : o->tex;
                t = (bt && !bt->is_destroyed()) ? bt : nullptr;
            } else {
                switch (tp.kind) {
                    case Material::PassDrawPlan::TexPlan::SpriteMain:
                        t = (main_tex && !main_tex->is_destroyed()) ? main_tex : nullptr;
                        break;
                    case Material::PassDrawPlan::TexPlan::MatProp: {
                        Texture* bt = mall[size_t(tp.mat_idx)].second.texture();
                        t = (bt && !bt->is_destroyed()) ? bt : nullptr;
                        break;
                    }
                    case Material::PassDrawPlan::TexPlan::Global:
                        if (const PropValue* gv = global_properties().find(tp.prop)) {
                            Texture* bt = gv->texture();
                            t = (bt && !bt->is_destroyed()) ? bt : nullptr;
                        }
                        break;
                    case Material::PassDrawPlan::TexPlan::DefaultOnly:
                    case Material::PassDrawPlan::TexPlan::LightTex0:
                    case Material::PassDrawPlan::TexPlan::LightTexB0:
                        break;
                }
            }
            gfx::Texture* g = t ? t->gpu() : nullptr;
            if (!g) {
                if (!tp.default_gpu) tp.default_gpu = default_for(&sd, tp.prop);
                g = tp.default_gpu;
            }
            dev->set_texture(tp.stage, tp.slot, g);
            if (tp.sampler_slot >= 0) dev->set_sampler(tp.stage, tp.sampler_slot, t ? t->sampler() : gfx::Sampler());
        }
        for (size_t i = smp_lo; i < smp_hi; ++i) {
            const auto& is = plan.inline_samplers[i];
            dev->set_sampler(is.stage, is.slot, is.sampler);
        }
    };
    bind_stage(0, plan.vs_cb_count, 0, plan.vs_texel_count, 0, plan.vs_tex_count, 0, plan.vs_smp_count);
    bind_stage(plan.vs_cb_count, plan.cbs.size(), plan.vs_texel_count, plan.texel_patches.size(), plan.vs_tex_count,
               plan.textures.size(), plan.vs_smp_count, plan.inline_samplers.size());

    static gfx::DrawCall geometry;
    geometry.vs = pc.programs.vs;
    geometry.ps = pc.programs.ps;
    if (any_state_ovr) {
        static PropertySheet state_ovr_sheet;
        build_sprite_override_sheet(state_ovr_sheet, main_tex, alpha_tex, sec_tex, sec_count, mpb);
        const Props state_props{&state_ovr_sheet, &material->props, &sd, nullptr};
        geometry.state = resolve_state(pass.state, state_props, cam.into_texture);
    } else {
        geometry.state = plan.base_state;
        geometry.state.front_ccw = cam.into_texture;
    }
    if (g_stencil_override || g_reserved_stencil_bits) {
        apply_engine_stencil(geometry.state, g_stencil_override, g_reserved_stencil_bits);
    }
    geometry.attribs = call.attribs;
    geometry.attrib_count = call.attrib_count;
    const int sc = call.stream_count < 0 ? 0 : (call.stream_count > 16 ? 16 : call.stream_count);
    geometry.stream_count = sc;
    for (int i = 0; i < sc; ++i) geometry.streams[i] = call.streams[i];
    geometry.index_buffer = call.index_buffer;
    geometry.index32 = call.index32;
    geometry.topology = call.topology;
    geometry.index_count = call.index_count;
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
                kw.emplace_back(add_kind_keyword(AddKind(entry - 2)));
            }
            const ShaderPass& pass = sub->passes[size_t(pass_index)];
            const ProgramVariant* vs = select_variant(sd, pass.vs, kw);
            const ProgramVariant* ps = select_variant(sd, pass.ps, kw);
            if (vs && ps) {
                const PairPrograms pp = pair_programs(*vs, *ps);
                if (pp.vs && pp.ps) {
                    pc.vs = vs;
                    pc.ps = ps;
                    pc.programs = pp;
                    pc.single_pass_index = pass_index;
                    pc.valid_single_pass = true;
                }
            }
        }
    }
    return pc.valid_single_pass ? &pc : nullptr;
}

// Draws a lit material (its camera pass is ForwardBase, `base_index`) for the current light target: the base pass,
// then one ForwardAdd pass per further per-pixel light. `exec(pass, pass_cache, call)` draws one of them the way the
// caller's fast path draws its single pass.
template <class Exec>
void draw_lit(const Material* material, const ShaderData& sd, const SubShader* sub, Material::PassCache& base_pc,
              const gfx::DrawCall& call, Exec&& exec) {
    const int base_index = base_pc.single_pass_index;
    if (!lighting_matters(base_pc.light_reads)) {
        // No light and no ambient it reads: the unlit draw, as before lights existed.
        exec(sub->passes[size_t(base_index)], base_pc, call);
        return;
    }
    Material::LitPasses& lp = lit_passes(material, sd, sub, base_index);
    const ObjectLights& ol = object_lights();
    gfx::DrawCall nc;
    gfx::VertexAttrib na[18];
    const gfx::DrawCall& c = with_default_normals(call, nc, na);
    if (Material::PassCache* b = lit_entry(lp, material, sd, sub, ol.vertex_lights ? 1 : 0)) {
        g_lit_block = ol.base;
        exec(sub->passes[size_t(base_index)], *b, c);
    }
    for (uint32_t i = 0; i < ol.add_count && lp.add_index >= 0; i++) {
        if (Material::PassCache* a = lit_entry(lp, material, sd, sub, 2 + int(ol.add_kind[i]))) {
            g_lit_block = ol.add[i];
            exec(sub->passes[size_t(lp.add_index)], *a, c);
        }
    }
    g_lit_block = nullptr;
}

}  // namespace

bool submit_draw_call(Material* material, const PropertySheet* override_props,
                      const std::vector<std::string>* extra_keywords, const Matrix4& world, bool camera_pass_only,
                      const gfx::DrawCall& call) {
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
            const bool plan = !override_props && draw_plan_enabled();
            Props props{override_props, &material->props, &sd, nullptr};
            DrawEnv env = plan ? DrawEnv{} : make_env(world);
            draw_lit(material, sd, sub, *pc, call,
                     [&](const ShaderPass& pass, Material::PassCache& lpc, const gfx::DrawCall& c) {
                         if (plan)
                             execute_pass_draw_plan(dev, material, sd, pass, lpc, DrawPlanKind::Direct, nullptr, world, c);
                         else
                             draw_pass_resolved(dev, pass, *lpc.vs, *lpc.ps, lpc.programs, props, env, c);
                     });
            return true;
        }
        if (pc->programs.vs && pc->programs.ps) {
            if (!override_props && draw_plan_enabled()) {
                execute_pass_draw_plan(dev, material, sd, sub->passes[size_t(pc->single_pass_index)], *pc,
                                       DrawPlanKind::Direct, nullptr, world, call);
            } else {
                Props props{override_props, &material->props, &sd, nullptr};
                DrawEnv env = make_env(world);
                draw_pass_resolved(dev, sub->passes[size_t(pc->single_pass_index)], *pc->vs, *pc->ps, pc->programs,
                                   props, env, call);
            }
        }
        return true;
    }
    Props props{override_props, &material->props, &sd, nullptr};
    DrawEnv env = make_env(world);
    const std::vector<std::string>* kws = merge_keywords(material->keywords, extra_keywords);
    for (const ShaderPass& pass : sub->passes) {
        if (camera_pass_only && !pass_drawn_by_camera(pass)) continue;
        if (camera_pass_only && light_mode_of(pass) == LightMode::ForwardBase) {
            draw_pass_lit(material, sd, *sub, pass, props, *kws, env, call);
            continue;
        }
        draw_pass(sd, pass, props, *kws, env, call);
    }
    return true;
}

bool submit_plain_sprite_draw(Material* material, Texture* main_tex, const Matrix4& world, const gfx::DrawCall& call,
                              bool world_is_identity) {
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
            if (pc->lit_base) {
                draw_lit(material, sd, sub, *pc, call,
                         [&](const ShaderPass& pass, Material::PassCache& lpc, const gfx::DrawCall& c) {
                             execute_pass_draw_plan(dev, material, sd, pass, lpc, DrawPlanKind::PlainSprite, main_tex,
                                                    world, c, world_is_identity);
                         });
                return true;
            }
            if (pc->programs.vs && pc->programs.ps) {
                execute_pass_draw_plan(dev, material, sd, sub->passes[size_t(pc->single_pass_index)], *pc,
                                       DrawPlanKind::PlainSprite, main_tex, world, call, world_is_identity);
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
                                       bool world_is_identity) {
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
            if (pc->lit_base) {
                draw_lit(material, sd, sub, *pc, call,
                         [&](const ShaderPass& pass, Material::PassCache& lpc, const gfx::DrawCall& c) {
                             execute_pass_draw_plan_with_sprite_overrides(dev, material, sd, pass, lpc, main_tex,
                                                                          alpha_tex, sec_tex, sec_count, mpb, world, c,
                                                                          world_is_identity);
                         });
                return true;
            }
            if (pc->programs.vs && pc->programs.ps) {
                execute_pass_draw_plan_with_sprite_overrides(dev, material, sd, sub->passes[size_t(pc->single_pass_index)],
                                                             *pc, main_tex, alpha_tex, sec_tex, sec_count, mpb, world,
                                                             call, world_is_identity);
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

bool material_has_drawable_pass(Material* material, bool camera_pass_only) {
    gfx::Device* dev = device();
    if (!dev || !material || material->is_destroyed() || !material->shader || material->shader->is_destroyed() ||
        !material->shader->data)
        return false;
    const ShaderData& sd = *material->shader->data;
    const SubShader* sub = sd.active();
    if (!sub) return false;
    Material::PassCache* pc = resolve_material_pass_cache(material, sd, sub, nullptr, camera_pass_only, false);
    if (pc) {
        if (!pc->drawable_pass_checked) {
            pc->drawable_pass_checked = true;
            if (pc->valid_single_pass) {
                pc->has_drawable_pass =
                    (pc->grab_pass_index >= 0) || (pc->programs.vs != nullptr && pc->programs.ps != nullptr);
            } else {
                bool any = false;
                const std::vector<std::string>* kws = merge_keywords(material->keywords, nullptr);
                for (const ShaderPass& pass : sub->passes) {
                    if (camera_pass_only && !pass_drawn_by_camera(pass)) continue;
                    if (pass.type == 2) {
                        if (dev->grabs()) {
                            any = true;
                            break;
                        }
                        continue;
                    }
                    if (pass.type != 0) continue;
                    const ProgramVariant* vs = select_variant(sd, pass.vs, *kws);
                    const ProgramVariant* ps = select_variant(sd, pass.ps, *kws);
                    if (!vs || !ps) continue;
                    const PairPrograms pp = pair_programs(*vs, *ps);
                    if (pp.vs && pp.ps) {
                        any = true;
                        break;
                    }
                }
                pc->has_drawable_pass = any;
            }
        }
        return pc->has_drawable_pass;
    }
    return true;
}
namespace {

bool prop_value_equal(const PropValue& a, const PropValue& b) {
    if (a.type() != b.type()) return false;
    switch (a.type()) {
        case PropValue::Type::Float:
        case PropValue::Type::Int:
        case PropValue::Type::Vector: {
            float va[4], vb[4];
            a.copy_vec4(va);
            b.copy_vec4(vb);
            return std::memcmp(va, vb, sizeof(va)) == 0;
        }
        case PropValue::Type::Texture: {
            if (a.texture() != b.texture()) return false;
            float sa[4], sb[4];
            a.copy_st(sa);
            b.copy_st(sb);
            return std::memcmp(sa, sb, sizeof(sa)) == 0;
        }
        case PropValue::Type::Matrix: {
            float ma[16], mb[16];
            a.copy_matrix(ma);
            b.copy_matrix(mb);
            return std::memcmp(ma, mb, sizeof(ma)) == 0;
        }
        case PropValue::Type::Array: {
            const size_t n = a.array_size();
            if (n != b.array_size()) return false;
            if (n == 0) return true;
            return std::memcmp(a.array_data(), b.array_data(), n * sizeof(float)) == 0;
        }
    }
    return false;
}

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

inline bool mat4_bits_equal(const Matrix4& a, const Matrix4& b) {
    uint32_t ua[16], ub[16];
    std::memcpy(ua, a.m, sizeof(ua));
    std::memcpy(ub, b.m, sizeof(ub));
    uint32_t diff = 0;
    for (int i = 0; i < 16; ++i) diff |= (ua[i] ^ ub[i]);
    return diff == 0;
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
        uint32_t a, b;
        const float fa = gv->as_float(), fb = dep.value.as_float();
        std::memcpy(&a, &fa, 4);
        std::memcpy(&b, &fb, 4);
        return a == b;
    }
    return prop_value_equal(*gv, dep.value);
}

void record_pass_state_global_deps(CachedDrawBinding& b, const PassState& s, const Props& props) {
    auto rec = [&](const StateValue& sv) {
        if (sv.prop >= 0) record_global_dep(b, sv.prop, props);
    };
    rec(s.src);
    rec(s.dst);
    rec(s.src_alpha);
    rec(s.dst_alpha);
    rec(s.op);
    rec(s.op_alpha);
    rec(s.col_mask);
    rec(s.ztest);
    rec(s.zwrite);
    rec(s.cull);
    rec(s.zclip);
    rec(s.offset_factor);
    rec(s.offset_units);
    if (s.has_stencil) {
        rec(s.stencil_ref);
        rec(s.stencil_read_mask);
        rec(s.stencil_write_mask);
        auto rec_face = [&](const StencilOpState& face, const StencilOpState& base) {
            rec(stencil_face_value(face.comp, base.comp, 8.0f));
            rec(stencil_face_value(face.pass, base.pass, 0.0f));
            rec(stencil_face_value(face.fail, base.fail, 0.0f));
            rec(stencil_face_value(face.zfail, base.zfail, 0.0f));
        };
        rec_face(s.stencil_op_front, s.stencil_op);
        rec_face(s.stencil_op_back, s.stencil_op);
    }
}

}  // namespace

bool cached_draw_binding_ready(const CachedDrawBinding& b, const Material* material,
                               const std::vector<std::string>* extra_keywords, bool camera_pass_only) {
    if (!b.valid || g_stencil_override != nullptr) return false;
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
        mat4_bits_equal(key.view, g_gl.view) && mat4_bits_equal(key.proj, g_gl.proj)) {
        return true;
    }
    key.view = g_gl.view;
    key.proj = g_gl.proj;
    key.target_w = g_target_w;
    key.target_h = g_target_h;
    key.valid = true;
    return false;
}

bool submit_draw_call_cached(CachedDrawBinding& b, Material* material, const PropertySheet* override_props,
                             const std::vector<std::string>* extra_keywords, const Matrix4& world,
                             bool camera_pass_only, const gfx::DrawCall& call, bool prevalidated,
                             bool env_unchanged) {
    gfx::Device* dev = device();
    if (!dev || !material || material->is_destroyed() || !material->shader || material->shader->is_destroyed() ||
        !material->shader->data || call.index_count == 0)
        return false;

    const bool ready = prevalidated ? true : cached_draw_binding_ready(b, material, extra_keywords, camera_pass_only);
    if (ready) {
        if (!b.env_params.empty() && !(env_unchanged && !b.reads_camera_params)) {
            bool need_env_update = false;
            if (b.target_w != g_target_w || b.target_h != g_target_h ||
                !mat4_bits_equal(b.world, world) || !mat4_bits_equal(b.view, g_gl.view) ||
                !mat4_bits_equal(b.proj, g_gl.proj)) {
                need_env_update = true;
            } else if (b.reads_camera_params) {
                const Camera* cam = g_current;
                const float cn = cam ? cam->near_clip : 0.3f;
                const float cf = cam ? cam->far_clip : 1000.0f;
                const float co = cam ? cam->orthographic_size : 1.0f;
                const bool cor = cam ? cam->orthographic : false;
                if (b.camera != cam || b.cam_near != cn || b.cam_far != cf || b.cam_ortho_size != co ||
                    b.cam_ortho != cor) {
                    need_env_update = true;
                }
            }
            if (need_env_update) {
                DrawEnv env = make_env(world);
                for (const auto& ep : b.env_params) {
                    auto& cb = b.cbs[ep.cb_index];
                    const CBParam& cp = *ep.param;
                    if (cp.offset < 0 || size_t(cp.offset) >= cb.bytes.size()) continue;
                    float v[16] = {};
                    if (builtin_value(cp.prop, env, v)) {
                        pack_param(cp, v, 1, cb.bytes.data() + cp.offset, cb.bytes.size() - size_t(cp.offset));
                        cb.version = next_cb_version();
                    }
                }
                b.world = world;
                b.view = g_gl.view;
                b.proj = g_gl.proj;
                b.target_w = g_target_w;
                b.target_h = g_target_h;
                b.camera = g_current;
                b.cam_near = g_current ? g_current->near_clip : 0.3f;
                b.cam_far = g_current ? g_current->far_clip : 1000.0f;
                b.cam_ortho_size = g_current ? g_current->orthographic_size : 1.0f;
                b.cam_ortho = g_current ? g_current->orthographic : false;
            }
        }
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
                            v[0] = std::sin(st / 8);
                            v[1] = std::sin(st / 4);
                            v[2] = std::sin(st / 2);
                            v[3] = std::sin(st);
                            break;
                        case Builtins::CosTime:
                            v[0] = std::cos(st / 8);
                            v[1] = std::cos(st / 4);
                            v[2] = std::cos(st / 2);
                            v[3] = std::cos(st);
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
            Vector3 cp_pos{0.0f, 0.0f, 0.0f};
            if (g_current && g_current->game_object && g_current->game_object->transform())
                cp_pos = g_current->game_object->transform()->position();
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
        dev->draw(geometry);
        return true;
    }

    const ShaderData& sd = *material->shader->data;
    const SubShader* sub = sd.active();
    if (!sub) return false;
    const Material::PassCache* pc =
        resolve_material_pass_cache(material, sd, sub, extra_keywords, camera_pass_only, false);
    if (!pc || !pc->valid_single_pass || pc->grab_pass_index >= 0 || g_stencil_override != nullptr) {
        b.clear();
        return submit_draw_call(material, override_props, extra_keywords, world, camera_pass_only, call);
    }
    if (!pc->programs.vs || !pc->programs.ps) return true;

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
                if (kind != Builtins::None && kind != Builtins::WorldTransformParams &&
                    kind != Builtins::ColorSpaceDouble) {
                    if (kind == Builtins::Time || kind == Builtins::SinTime || kind == Builtins::CosTime ||
                        kind == Builtins::DeltaTime) {
                        b.time_params.push_back({cb_idx, &cp, kind});
                    } else if (kind == Builtins::CameraPos) {
                        b.cam_pos_params.push_back({cb_idx, &cp, kind});
                    } else {
                        b.env_params.push_back({cb_idx, &cp, kind});
                        if (kind == Builtins::ProjectionParams || kind == Builtins::ZBufferParams ||
                            kind == Builtins::OrthoParams) {
                            b.reads_camera_params = true;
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
        for (const TexBinding& tb : v.textures) {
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
            gfx::Sampler s;
            uint32_t filt = is.flags & 3;
            s.filter = filt == 0 ? gfx::Filter::Point : filt == 1 ? gfx::Filter::Bilinear : gfx::Filter::Trilinear;
            s.wrap_u = gfx::Wrap((is.flags >> 2) & 3);
            s.wrap_v = gfx::Wrap((is.flags >> 4) & 3);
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
    b.state = resolve_state(pass.state, props, env.into_texture);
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
    b.world = world;
    b.view = g_gl.view;
    b.proj = g_gl.proj;
    b.target_w = g_target_w;
    b.target_h = g_target_h;
    b.camera = g_current;
    b.cam_near = g_current ? g_current->near_clip : 0.3f;
    b.cam_far = g_current ? g_current->far_clip : 1000.0f;
    b.cam_ortho_size = g_current ? g_current->orthographic_size : 1.0f;
    b.cam_ortho = g_current ? g_current->orthographic : false;
    b.cam_pos = {0.0f, 0.0f, 0.0f};
    if (g_current && g_current->game_object && g_current->game_object->transform())
        b.cam_pos = g_current->game_object->transform()->position();
    b.last_shader_time = shader_time();
    b.last_delta_time = player::state.delta_time;
    b.valid = true;

    gfx::DrawCall geometry = call;
    geometry.vs = b.vs;
    geometry.ps = b.ps;
    geometry.state = b.state;
    dev->draw(geometry);
    return true;
}

void submit_mesh_draw(Mesh* mesh, int submesh, const Matrix4& world, Material* material,
                      const PropertySheet* override_props, const std::vector<std::string>* extra_keywords) {
    if (!device() || !mesh || mesh->is_destroyed() || !material || material->is_destroyed() || !material->shader ||
        material->shader->is_destroyed() || !material->shader->data)
        return;
    const ShaderData& sd = *material->shader->data;
    const SubShader* sub = sd.active();
    if (!sub) return;
    // A triangle or quad submesh whose vertices all sit at one point covers no pixel, unless the vertex shader moves
    // them apart: nothing to draw, and no texture of the material needs to be on the device for it.
    const int topo = mesh->topology(submesh);
    if ((topo == 0 || topo == 2) && mesh->positions_collapsed() &&
        !material_may_displace_ui_vertices(material, extra_keywords))
        return;
    MeshCall mc;
    if (!mesh_geometry(mesh, submesh, mc)) return;

    const std::vector<std::string>* kws = merge_keywords(material->keywords, extra_keywords);
    Props props{override_props, &material->props, &sd, nullptr};
    DrawEnv env = make_env(world);
    for (const ShaderPass& pass : sub->passes) {
        if (!pass_drawn_by_camera(pass)) continue;
        if (light_mode_of(pass) == LightMode::ForwardBase) {
            draw_pass_lit(material, sd, *sub, pass, props, *kws, env, mc.call);
            continue;
        }
        draw_pass(sd, pass, props, *kws, env, mc.call);
    }
}

void forget_texture_in_renderer(Texture* t) {
    if (!t) return;
    g_pass.props.forget_texture(t);
    for (Queued& q : g_queue) {
        if (q.has_props) q.props.forget_texture(t);
        if (q.quad_stand_in == t) q.quad_stand_in = nullptr;
    }
    for (StagedQuad& sq : g_staged_quads) {
        if (sq.q.texture == t) sq.q.texture = nullptr;
    }
}

bool texture_pending_draw(const gfx::Texture* t) {
    if (!t) return false;
    for (const PreparedPass* pp : g_pending_passes) {
        if (!pp) continue;
        for (const PreparedPass::Tex& tx : pp->textures) {
            if (tx.texture == t) return true;
        }
    }
    return false;
}

void for_each_queued_draw_object(void (*fn)(Object*, void*), void* ctx) {
    if (!fn) return;
    for (const auto& [id, v] : g_pass.props.all())
        if (Texture* t = v.texture()) fn(t, ctx);
    for (const Queued& q : g_queue) {
        if (q.mesh) fn(q.mesh, ctx);
        if (q.material) fn(q.material, ctx);
        if (q.camera) fn(q.camera, ctx);
        if (q.quad_stand_in) fn(q.quad_stand_in, ctx);
        if (q.has_props) {
            for (const auto& [id, v] : q.props.all())
                if (Texture* t = v.texture()) fn(t, ctx);
        }
    }
    for (const StagedQuad& sq : g_staged_quads) {
        if (sq.q.material) fn(sq.q.material, ctx);
        if (sq.q.texture) fn(sq.q.texture, ctx);
    }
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

}  // namespace radical::render

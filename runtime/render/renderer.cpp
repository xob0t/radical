#include "render/renderer.h"
#include "render/visibility.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstddef>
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
#include "gfx/caps.h"
#include "gfx/gpu_cost.h"
#include "particles/particles.h"
#include "player/active.h"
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
#include "render/scene_internal.h"
#include "render/sprite.h"
#include "render/texture_pack.h"
#include "render/ui.h"
#include "scripting/icalls.h"
#include "render/renderer_internal.h"

#ifdef __vita__
#include "gfx/gxm/gxm.h"
#endif

namespace radical::render {

using namespace detail;

// --- state ---------------------------------------------------------------------------------

namespace detail {

MatrixState g_gl;
uint64_t g_gl_ver = 1;
Camera* g_current = nullptr;
int g_frame = 0;
bool g_target_is_texture = false;
RenderTexture* g_target_rt = nullptr;  // the device's colour target now; null: the back buffer
int g_target_w = 0, g_target_h = 0;
bool g_deferred_blit_or_target_dirty = false;

float parse_render_scale(const char* env_value) {
    if (!env_value || !*env_value) return 1.0f;
    char* end = nullptr;
    const float v = std::strtof(env_value, &end);
    if (end == env_value || !std::isfinite(v) || v <= 0.0f) return 1.0f;
    while (*end && std::isspace(static_cast<unsigned char>(*end))) ++end;
    if (*end != '\0') return 1.0f;
    const float clamped = std::clamp(v, 0.25f, 1.0f);
    return clamped >= 0.999f ? 1.0f : clamped;
}

void compute_scaled_rt_size(int base_w, int base_h, float scale, int align, int& out_w, int& out_h) {
    const int bw = std::max(1, base_w);
    const int bh = std::max(1, base_h);
    if (!(scale > 0.0f) || scale >= 0.999f) {
        out_w = bw;
        out_h = bh;
        return;
    }
    const float s = std::clamp(scale, 0.25f, 1.0f);
    auto scale_dim = [&](int dim) -> int {
        int r = int(std::lround(double(dim) * double(s)));
        if (align > 1 && dim >= align) {
            r = ((r + align / 2) / align) * align;
            if (r < align) r = align;
        }
        return std::clamp(r, 1, dim);
    };
    out_w = scale_dim(bw);
    out_h = scale_dim(bh);
}

}  // namespace detail

namespace {

Rect g_pixel_viewport{0, 0, 0, 0};  // the last set_pixel_viewport
std::vector<MatrixState> g_gl_stack;
RenderTexture* g_active = nullptr;
RenderProbeHooks g_render_probe_hooks;
std::atomic<bool> g_render_texture_release_pending{false};
uint64_t g_last_canvas_sweep_camera_gen = 0;
FrameSweepStats g_frame_sweep_stats{};

inline void touch_gl() { ++g_gl_ver; }

// Deferred identity Graphics.Blit(src, dst) elision: when an identity BlitCopy (no material,
// default full UV, no flip, no sub-viewport, matching 2D color format/dimensions) targets or reads
// a temporary RenderTexture, record the copy and defer GPU work. If src is released/retired before
// any conflicting read or write, swap src->color into dst->color in O(1) (eliminating both the
// fullscreen BlitCopy draw and any eager GPU allocation of dst->color while keeping dst->depth).
// If overwritten, dst-released, or cancelled by a copy_back round-trip, drop it with zero GPU work;
// on any earlier conflicting read/write/clear/mutation, materialize it transparently.
struct DeferredBlit {
    RenderTexture* src = nullptr;
    RenderTexture* dst = nullptr;
    bool active() const { return src != nullptr && dst != nullptr; }
};
DeferredBlit g_deferred_blit;
bool g_device_target_dirty = false;
bool g_flushing_deferred_blit = false;
BlitElisionStats g_blit_elision_stats{};

inline void update_deferred_dirty_flag() {
    g_deferred_blit_or_target_dirty = g_deferred_blit.active() || g_device_target_dirty;
}

void blit_quad_rect(Texture* src, RenderTexture* dst, Material* mat, int pass, bool flip_v,
                    float u0, float v0, float u1, float v1, const Rect* dst_vp = nullptr);
void bind_device_target(RenderTexture* rt);
void set_pixel_viewport(const Rect& r);
Material* blit_material();

bool blit_material_usable() {
    Material* bm = blit_material();
    if (!bm || bm->is_destroyed() || !bm->shader || bm->shader->is_destroyed() || !bm->shader->data) return false;
    const SubShader* sub = bm->shader->data->active();
    return sub && !sub->passes.empty();
}

bool can_swap_color_attachments(const RenderTexture* src, const RenderTexture* dst,
                                bool allow_retiring_src = false) {
    if (!src || !dst || src == dst || (!allow_retiring_src && src->is_destroyed()) || dst->is_destroyed())
        return false;
    if (!src->color || src->released) return false;
    if (src->width <= 0 || src->height <= 0 || src->width != dst->width || src->height != dst->height) return false;
    if (src->color_format == fmt::None || src->color_format != dst->color_format) return false;
    if (src->dimension != 2 || dst->dimension != 2 || src->volume_depth != 1 || dst->volume_depth != 1) return false;
    if (src->msaa != 1 || dst->msaa != 1) return false;
    if (src->use_mipmap || dst->use_mipmap || src->mip_count > 1 || dst->mip_count > 1) return false;
    if (src->srgb != dst->srgb) return false;
    if (src->buffer_token != 0 || dst->buffer_token != 0) return false;
    // Validate src->color matches src's live descriptor (reject stale GPU texture if mutated without Release/Create).
    const gfx::TextureDesc& sd = src->color->desc;
    if (sd.width != src->width || sd.height != src->height || src->created_gformat != src->color_format ||
        (sd.mips != 1 && src->created_mips != 1))
        return false;
    if (dst->color && !dst->released) {
        const gfx::TextureDesc& dd = dst->color->desc;
        if (sd.width != dd.width || sd.height != dd.height || sd.format != dd.format || sd.mips != dd.mips)
            return false;
    }
    if (texture_pending_draw(src->color.get())) return false;
    if (dst->color && texture_pending_draw(dst->color.get())) return false;
    return true;
}

bool can_defer_identity_blit(Texture* src, RenderTexture* dst, Material* mat, int pass, bool flip_v,
                             float u0, float v0, float u1, float v1, const Rect* dst_vp) {
    if (g_flushing_deferred_blit || mat != nullptr || pass != -1 || flip_v || dst_vp != nullptr) return false;
    if (u0 != 0.0f || v0 != 0.0f || u1 != 1.0f || v1 != 1.0f) return false;
    if (transient_overrides_active() || !device() || !blit_material_usable()) return false;
    auto* src_rt = src ? fast_object_cast<RenderTexture>(src) : nullptr;
    if (!can_swap_color_attachments(src_rt, dst)) return false;
    const bool src_temp = src_rt->temporary && src_rt->temporary_in_use;
    const bool dst_temp = dst->temporary && dst->temporary_in_use;
    return src_temp || dst_temp;
}

void cancel_deferred_blit() {
    if (!g_deferred_blit.active()) return;
    g_deferred_blit = {};
    g_blit_elision_stats.cancelled++;
    update_deferred_dirty_flag();
}

bool try_handoff_deferred_blit(bool allow_retiring_src = false) {
    if (!g_deferred_blit.active()) return false;
    RenderTexture* s = g_deferred_blit.src;
    RenderTexture* d = g_deferred_blit.dst;
    if (!can_swap_color_attachments(s, d, allow_retiring_src)) return false;
    // If dst had a deferred RenderTexture.Release() pending, drop both its stale color and depth
    // buffers so neither leaks into src nor gets paired with the new color attachment.
    if (d->released) {
        d->color.reset();
        d->depth.reset();
        d->created_color_format = gfx::Format::Unknown;
        d->created_gformat = fmt::None;
        d->created_mips = 0;
    } else if (d->depth && (d->depth_format == fmt::None || d->depth->desc.width != d->width ||
                            d->depth->desc.height != d->height ||
                            d->depth->desc.format != fmt::to_device(d->depth_format))) {
        // Never leave a stale/mismatched depth attachment paired with the handed-off color buffer.
        d->depth.reset();
    }
    std::swap(d->color, s->color);
    std::swap(d->created_color_format, s->created_color_format);
    std::swap(d->created_gformat, s->created_gformat);
    std::swap(d->created_mips, s->created_mips);
    d->released = false;
    d->buffer_token = 0;
    s->buffer_token = 0;
    bump_render_texture_state_generation();
    g_deferred_blit = {};
    g_blit_elision_stats.handoffs++;
    if (g_target_rt == s) {
        if (gfx::Device* dev = device()) dev->set_render_target(nullptr, nullptr);
        g_device_target_dirty = true;
    }
    update_deferred_dirty_flag();
    return true;
}

void flush_deferred_blit(bool allow_retiring_src = false) {
    if (!g_deferred_blit.active() || g_flushing_deferred_blit) return;
    RenderTexture* s = g_deferred_blit.src;
    RenderTexture* d = g_deferred_blit.dst;
    g_deferred_blit = {};
    update_deferred_dirty_flag();
    if (!s || (!allow_retiring_src && s->is_destroyed()) || !d || d->is_destroyed()) return;

    g_blit_elision_stats.flushed++;
    g_flushing_deferred_blit = true;
    if (s->is_destroyed()) {
        // Retiring source: Object::retire() already marked s->destroyed before on_retire(), so
        // shader-based texture_of() would reject s; copy the live GPU color buffer directly.
        gfx::Device* dev = device();
        if (dev && s->color && d->create() && d->color) {
            const gfx::TextureDesc& sd = s->color->desc;
            const gfx::TextureDesc& dd = d->color->desc;
            if (sd.width == dd.width && sd.height == dd.height && sd.format == dd.format)
                dev->copy_texture(s->color.get(), d->color.get());
        }
        g_flushing_deferred_blit = false;
        update_deferred_dirty_flag();
        return;
    }

    RenderTexture* saved_active = g_active;
    RenderTexture* saved_target_rt = g_target_rt;
    const Rect saved_vp = g_pixel_viewport;
    Camera* saved_cur = g_current;
    g_current = nullptr;
    touch_gl();

    {
        // Replay with clean transient overrides (no StencilOverride, reserved stencil bits, or light
        // scissor installed between deferring the Blit and materializing it).
        ScopedClearTransientOverrides clear_overrides;
        blit_quad_rect(s, d, nullptr, -1, false, 0.0f, 0.0f, 1.0f, 1.0f, nullptr);
    }

    g_current = saved_cur;
    g_flushing_deferred_blit = false;
    g_active = saved_active;
    if (saved_target_rt != d) {
        bind_device_target(saved_target_rt);
        set_pixel_viewport(saved_vp);
    } else {
        g_device_target_dirty = false;
        set_pixel_viewport(saved_vp);
    }
    touch_gl();
    update_deferred_dirty_flag();
}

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
    if (w <= 0 || h <= 0) return false;
    // Rows come bottom first; PNG wants top first. Flip in-place to avoid a second full-frame allocation.
    const size_t row = size_t(w) * 4;
    if (rgba.size() < row * size_t(h)) return false;
    std::vector<uint8_t> tmp(row);
    for (int y = 0; y < h / 2; y++) {
        uint8_t* top = &rgba[size_t(y) * row];
        uint8_t* bot = &rgba[size_t(h - 1 - y) * row];
        std::memcpy(tmp.data(), top, row);
        std::memcpy(top, bot, row);
        std::memcpy(bot, tmp.data(), row);
    }
    // The presented back buffer has no transparency on screen: force opaque alpha so cameras that
    // clear to (0, 0, 0, 0) do not appear white in PNG viewers when no post-process overwrites alpha.
    if (!rt) {
        for (size_t i = 3; i < rgba.size(); i += 4) rgba[i] = 255;
    }
    return image::write_png(path, rgba.data(), w, h);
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
                       ? fast_object_cast<RenderTexture>(cam->target_texture)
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

struct StagedQuad {
    QuadPush q;
    uint64_t queue_seq = 0;
};
std::vector<StagedQuad> g_staged_quads;

}  // namespace

namespace detail {

std::vector<Queued> g_queue;

}  // namespace detail

namespace {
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
    // 4.5 MiB holds a full-screen 960x544 RGBA16F HDR or dual RGBA8 post-process/overlay target
    // (~3.99 MiB CDRAM) across idle gaps so toggling overlays or effects avoids mid-frame CDRAM reallocations,
    // while keeping steady CDRAM usage tightly bounded via the headroom floor.
    constexpr size_t kVitaCdramHeadroomFloor = size_t(6) << 20;
    if (gfx::gxm::free_memory().cdram_for_textures < kVitaCdramHeadroomFloor) return 0;
    return (size_t(9) << 20) / 2u;
#else
    return size_t(16) << 20;
#endif
}

void ensure_temp_rt_reclaim_installed() {
    if (g_temp_rt_reclaim_installed) return;
    g_temp_rt_reclaim_installed = true;
    gfx::set_temp_rt_reclaim_handler([](size_t bytes) {
        const uint64_t min_idle = gfx::reclaiming_proactively() ? kProactiveTempRtMinIdleFrames : 0;
        return reclaim_idle_temporaries(bytes, min_idle);
    });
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

void bind_device_target(RenderTexture* rt) {
    detail::flush_legacy_prepass_fast();
    detail::flush_opaque_forward_add_fast();
    if (!g_flushing_deferred_blit && rt && g_deferred_blit.dst == rt) flush_deferred_blit();
    g_device_target_dirty = false;
    update_deferred_dirty_flag();
    gfx::Device* dev = device();
    if (!dev) return;
    const bool prev_is_tex = g_target_is_texture;
    const int prev_w = g_target_w;
    const int prev_h = g_target_h;
    if (rt) {
        if (rt->released || !rt->attachments_ready()) rt->create();
        dev->set_render_target(rt->color.get(), rt->depth.get());
        g_target_is_texture = true;
        g_target_rt = rt;
    } else {
        dev->set_render_target(nullptr, nullptr);
        g_target_is_texture = false;
        g_target_rt = nullptr;
    }
    dev->target_size(g_target_w, g_target_h);
    if (g_target_is_texture != prev_is_tex || g_target_w != prev_w || g_target_h != prev_h) {
        touch_gl();
    }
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
    if (g_device_target_dirty) return;
    gfx::Viewport v;
    v.x = int(snapped.x);
    v.width = int(snapped.width);
    v.height = int(snapped.height);
    int y = int(snapped.y);
    v.y = g_target_is_texture ? y : g_target_h - y - v.height;
    dev->set_viewport(v);
}

// --- immediate geometry (GL and Blit) --------------------------------------------------------

struct ImmVertex {
    float pos[3];
    float uv[3];
    float color[4];
};
// GL.MultiTexCoord sets independent current values, latched by GL.Vertex.
// Keep the larger layout separate from blits and screen quads.
constexpr int kGLTexCoords = 8;
struct GLVertex {
    float pos[3]{};
    float color[4]{1, 1, 1, 1};
    float uv[kGLTexCoords][3]{};
};
std::vector<GLVertex> g_imm;
int g_imm_mode = -1;
GLVertex g_imm_current;
struct ImmVbState {
    std::unique_ptr<gfx::Buffer> imm_vb;
    gfx::Device* imm_vb_dev = nullptr;
    std::unique_ptr<gfx::Buffer> blit_vb_std;
    std::unique_ptr<gfx::Buffer> blit_vb_flip;
    gfx::Device* blit_vb_dev = nullptr;
};
// Never destroyed at CRT static teardown (device/counters may already be torn down on process exit).
ImmVbState& imm_vb_state() {
    static auto* s = new ImmVbState();
    return *s;
}

bool ensure_imm_vb(gfx::Device* dev, size_t bytes) {
    if (!dev) return false;
    auto& st = imm_vb_state();
    if (st.imm_vb_dev != dev || !st.imm_vb || st.imm_vb->size < bytes) {
        st.imm_vb = dev->create_buffer(gfx::BufferKind::Vertex, std::max<size_t>(bytes, 4096));
        st.imm_vb_dev = st.imm_vb ? dev : nullptr;
    }
    return st.imm_vb != nullptr;
}

// Static 6-vertex fullscreen quad buffers for Graphics.Blit (normal UV and vertically flipped UV),
// eliminating per-blit dynamic vertex uploads and keeping GXM vertex stream bindings constant.
gfx::Buffer* blit_full_quad_vb(gfx::Device* dev, bool flip_v) {
    if (!dev) return nullptr;
    auto& st = imm_vb_state();
    if (st.blit_vb_dev != dev) {
        st.blit_vb_std.reset();
        st.blit_vb_flip.reset();
        st.blit_vb_dev = dev;
    }
    auto& slot = flip_v ? st.blit_vb_flip : st.blit_vb_std;
    if (!slot) {
        const float tv0 = flip_v ? 1.0f : 0.0f;
        const float tv1 = flip_v ? 0.0f : 1.0f;
        const ImmVertex verts[6] = {
            {{0, 0, 0.1f}, {0, tv0, 0}, {1, 1, 1, 1}}, {{0, 1, 0.1f}, {0, tv1, 0}, {1, 1, 1, 1}},
            {{1, 1, 0.1f}, {1, tv1, 0}, {1, 1, 1, 1}}, {{0, 0, 0.1f}, {0, tv0, 0}, {1, 1, 1, 1}},
            {{1, 1, 0.1f}, {1, tv1, 0}, {1, 1, 1, 1}}, {{1, 0, 0.1f}, {1, tv0, 0}, {1, 1, 1, 1}},
        };
        slot = dev->create_buffer(gfx::BufferKind::Vertex, sizeof(verts), verts, gfx::BufferUsage::Static);
    }
    return slot.get();
}

// Draws `count` vertices of `stride` bytes laid out as `attribs` from the immediate vertex buffer.
void draw_immediate_raw(const void* verts, uint32_t count, uint32_t stride, const gfx::VertexAttrib* attribs,
                        int attrib_count, gfx::Topology topo, const ShaderData& sd, int pass_index, const Props& props,
                        const std::vector<std::string>& keywords, const Matrix4& world) {
    gfx::Device* dev = device();
    if (!dev || count == 0) return;
    size_t bytes = size_t(count) * stride;
    if (!ensure_imm_vb(dev, bytes)) return;
    gfx::Buffer* imm = imm_vb_state().imm_vb.get();
    if (!dev->update_buffer(imm, verts, bytes)) return;
    gfx::DrawCall c;
    c.attribs = attribs;
    c.attrib_count = attrib_count;
    c.streams[0] = {imm, stride, 0};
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

const gfx::VertexAttrib kImmVertexAttribs[3] = {
    {gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 3, 0, 0},
    {gfx::Semantic::TexCoord, 0, gfx::AttribFormat::Float32, 3, 0, 12},
    {gfx::Semantic::Color, 0, gfx::AttribFormat::Float32, 4, 0, 24},
};

void draw_immediate(const std::vector<ImmVertex>& tris, gfx::Topology topo, const ShaderData& sd, int pass_index,
                    const Props& props, const std::vector<std::string>& keywords, const Matrix4& world) {
    draw_immediate_raw(tris.data(), uint32_t(tris.size()), uint32_t(sizeof(ImmVertex)), kImmVertexAttribs, 3, topo, sd,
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
void release_camera_depth_rt_for_device_change();
}

void set_device_for_test(gfx::Device* dev) {
    detail::clear_quiet_bounds_slabs();
    release_camera_depth_rt_for_device_change();
    {
        auto& st = imm_vb_state();
        st.imm_vb.reset();
        st.imm_vb_dev = nullptr;
        st.blit_vb_std.reset();
        st.blit_vb_flip.reset();
        st.blit_vb_dev = nullptr;
    }
    g_deferred_blit = {};
    g_device_target_dirty = false;
    update_deferred_dirty_flag();
    particles::release_gpu_resources();
    g_test_device = dev;
    for (Ring& r : g_ring) {
        r.buf.reset();
        r.space.reset();
        ++r.buffer_gen;
        ++r.epoch;
    }
}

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
    else if (key == "bump") {
        // Unity rounds both axes down to 127. UnpackNormal multiplies red by alpha before remapping X.
        px[0] = px[1] = 127;
        px[2] = px[3] = 255;
    }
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
        if (auto* rt = fast_object_cast<RenderTexture>(c->target_texture)) {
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

namespace {

Rect compute_pixel_rect(int w, int h, const Rect& r) {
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

const Camera::GeoCache& get_camera_view_cache(const Camera* c, Camera::GeoCache& scratch) {
    if (c->has_custom_world_to_camera) {
        scratch.world_to_camera = c->custom_world_to_camera;
        scratch.world_to_local = c->custom_world_to_camera;
        scratch.world_to_local.m[2] = -scratch.world_to_local.m[2];
        scratch.world_to_local.m[6] = -scratch.world_to_local.m[6];
        scratch.world_to_local.m[10] = -scratch.world_to_local.m[10];
        scratch.world_to_local.m[14] = -scratch.world_to_local.m[14];
        return scratch;
    }
    const bool use_cache = !profile::main_thread_set() || profile::on_main();
    Camera::GeoCache& gc = use_cache ? c->geo_cache : scratch;
    Transform* t = c->game_object ? c->game_object->transform() : nullptr;
    const Camera::GeoCache::Pose pose =
        t ? Camera::GeoCache::Pose{t->position(), t->rotation()} : Camera::GeoCache::Pose{{0, 0, 0}, {0, 0, 0, 1}};
    if (!use_cache || !gc.view_valid || std::memcmp(&gc.pose, &pose, sizeof pose) != 0) {
        gc.pose = pose;
        gc.world_to_local = t ? Matrix4::trs(pose.position, pose.rotation, {1, 1, 1}).inverse() : Matrix4::identity();
        // scale(1, 1, -1) * world_to_local simply negates row 2.
        gc.world_to_camera = gc.world_to_local;
        gc.world_to_camera.m[2] = -gc.world_to_camera.m[2];
        gc.world_to_camera.m[6] = -gc.world_to_camera.m[6];
        gc.world_to_camera.m[10] = -gc.world_to_camera.m[10];
        gc.world_to_camera.m[14] = -gc.world_to_camera.m[14];
        gc.view_valid = true;
    }
    return gc;
}

const Camera::GeoCache& get_camera_proj_cache(const Camera* c, Camera::GeoCache& scratch) {
    const bool use_cache = !profile::main_thread_set() || profile::on_main();
    int w = 0, h = 0;
    bool to_texture = false;
    if (!c->is_destroyed() && c->target_texture && !c->target_texture->is_destroyed()) {
        if (auto* rt = fast_object_cast<RenderTexture>(c->target_texture)) {
            w = rt->width;
            h = rt->height;
            to_texture = true;
        }
    }
    if (!to_texture) {
        w = player::state.screen_width;
        h = player::state.screen_height;
        // A query never creates the device (and its window).
        if (gfx::Device* dev = gfx::existing_device()) dev->backbuffer_size(w, h);
    }
    // A camera that renders into a texture always covers all of it: rect is ignored (Camera.targetTexture).
    const Rect eff_rect = to_texture ? Rect{0, 0, 1, 1} : c->rect;
    const uint8_t flags = uint8_t((c->orthographic ? 1u : 0u) | (c->use_physical_properties ? 2u : 0u) |
                                  (to_texture ? 4u : 0u) | (c->has_custom_projection ? 8u : 0u));
    Camera::GeoCache& gc = use_cache ? c->geo_cache : scratch;
    const bool mode_match =
        c->has_custom_projection
            ? (std::memcmp(gc.projection.m, c->custom_projection.m, sizeof gc.projection.m) == 0)
            : (c->orthographic
                   ? (gc.ortho_size == c->orthographic_size)
                   : (gc.fov == c->field_of_view &&
                      (!c->use_physical_properties ||
                       (gc.lens_shift.x == c->lens_shift.x && gc.lens_shift.y == c->lens_shift.y))));
    if (use_cache && gc.proj_valid && gc.target_w == w && gc.target_h == h && gc.proj_flags == flags &&
        gc.rect.x == eff_rect.x && gc.rect.y == eff_rect.y && gc.rect.width == eff_rect.width &&
        gc.rect.height == eff_rect.height && gc.aspect_setting == c->aspect && gc.near_clip == c->near_clip &&
        gc.far_clip == c->far_clip && mode_match) {
        return gc;
    }
    gc.target_w = w;
    gc.target_h = h;
    gc.rect = eff_rect;
    gc.aspect_setting = c->aspect;
    gc.fov = c->field_of_view;
    gc.ortho_size = c->orthographic_size;
    gc.near_clip = c->near_clip;
    gc.far_clip = c->far_clip;
    gc.lens_shift = c->lens_shift;
    gc.proj_flags = flags;
    gc.pixel_rect = compute_pixel_rect(w, h, eff_rect);
    gc.computed_aspect =
        c->aspect > 0 ? c->aspect : (gc.pixel_rect.height > 0 ? gc.pixel_rect.width / gc.pixel_rect.height : 1.0f);
    if (c->has_custom_projection) {
        gc.projection = c->custom_projection;
    } else if (c->orthographic) {
        const float s = c->orthographic_size;
        gc.projection = Matrix4::ortho(-s * gc.computed_aspect, s * gc.computed_aspect, -s, s, c->near_clip, c->far_clip);
    } else {
        const float fov = c->field_of_view > 0.0f ? c->field_of_view : 60.0f;
        Matrix4 p = Matrix4::perspective(fov, gc.computed_aspect, c->near_clip, c->far_clip);
        // A physical camera's lens shift, in sensor sizes: the view moves by twice it in clip space (Unity's).
        if (c->use_physical_properties && (c->lens_shift.x != 0 || c->lens_shift.y != 0)) {
            p.at(0, 2) += 2 * c->lens_shift.x;
            p.at(1, 2) += 2 * c->lens_shift.y;
        }
        gc.projection = p;
    }
    gc.proj_valid = true;
    return gc;
}

}  // namespace

Rect camera_pixel_rect(const Camera* c) {
    if (c) {
        Camera::GeoCache scratch;
        return get_camera_proj_cache(c, scratch).pixel_rect;
    }
    int w, h;
    camera_target_size(nullptr, w, h);
    return compute_pixel_rect(w, h, Rect{0, 0, 1, 1});
}

// A camera's view ignores its transform's scale, its own and its parents' (Unity's worldToCameraMatrix is the transform's
// world-to-local without scale): a camera under a scaled canvas sees the world at its real size, and its near and far
// planes stay at their distances.
Matrix4 camera_world_to_local(const Camera* c) {
    if (!c) return Matrix4::identity();
    Camera::GeoCache scratch;
    return get_camera_view_cache(c, scratch).world_to_local;
}

Matrix4 camera_world_to_camera(const Camera* c) {
    if (!c) return Matrix4::scale(1, 1, -1);
    Camera::GeoCache scratch;
    return get_camera_view_cache(c, scratch).world_to_camera;
}

float camera_aspect(const Camera* c) {
    if (c) {
        Camera::GeoCache scratch;
        return get_camera_proj_cache(c, scratch).computed_aspect;
    }
    Rect pr = camera_pixel_rect(nullptr);
    return pr.height > 0 ? pr.width / pr.height : 1;
}

Matrix4 camera_projection(const Camera* c) {
    if (!c) return Matrix4::identity();
    Camera::GeoCache scratch;
    return get_camera_proj_cache(c, scratch).projection;
}

// A screen point (pixels, origin bottom-left; z the distance from the camera) to world space.
Vector3 camera_screen_to_world(const Camera* c, const Vector3& p) {
    if (!c) return p;
    Camera::GeoCache scratch_v, scratch_p;
    const Camera::GeoCache& gcv = get_camera_view_cache(c, scratch_v);
    const Camera::GeoCache& gcp = get_camera_proj_cache(c, scratch_p);
    const Rect& pr = gcp.pixel_rect;
    float nx = pr.width > 0 ? (p.x - pr.x) / pr.width * 2 - 1 : 0;
    float ny = pr.height > 0 ? (p.y - pr.y) / pr.height * 2 - 1 : 0;
    Matrix4 cam_to_world = gcv.world_to_camera.inverse();
    Vector3 local;
    if (c->orthographic && !c->has_custom_projection) {
        local = {nx * c->orthographic_size * gcp.computed_aspect, ny * c->orthographic_size, -p.z};
    } else {
        Matrix4 inv = gcp.projection.inverse();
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
    if (!c) return {(p.x + 1.0f) * 0.5f, (p.y + 1.0f) * 0.5f, p.z};
    Camera::GeoCache scratch_v, scratch_p;
    const Camera::GeoCache& gcv = get_camera_view_cache(c, scratch_v);
    const Camera::GeoCache& gcp = get_camera_proj_cache(c, scratch_p);
    // Apply world_to_camera first so camera-space subtraction retains full float32 precision at large coordinates.
    const Matrix4& w2c = gcv.world_to_camera;
    const float cx = w2c.m[0] * p.x + w2c.m[4] * p.y + w2c.m[8] * p.z + w2c.m[12];
    const float cy = w2c.m[1] * p.x + w2c.m[5] * p.y + w2c.m[9] * p.z + w2c.m[13];
    const float cz = w2c.m[2] * p.x + w2c.m[6] * p.y + w2c.m[10] * p.z + w2c.m[14];
    const float depth = -cz;
    const Matrix4& prj = gcp.projection;
    const float x = prj.m[0] * cx + prj.m[4] * cy + prj.m[8] * cz + prj.m[12];
    const float y = prj.m[1] * cx + prj.m[5] * cy + prj.m[9] * cz + prj.m[13];
    const float w = prj.m[3] * cx + prj.m[7] * cy + prj.m[11] * cz + prj.m[15];
    if (w == 0) return {0.5f, 0.5f, depth};
    const float inv_w = 1.0f / w;
    return {(x * inv_w + 1.0f) * 0.5f, (y * inv_w + 1.0f) * 0.5f, depth};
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
    return parent.mul_affine(Matrix4::trs(p, q, s));
}

Matrix4 transform_local_to_world(const Transform* t) {
    if (!t) return Matrix4::identity();
    if (!t->parent) return transform_local_matrix(t);
    Vector3 pos, wx, wy, wz;
    Quaternion rot;
    t->world_pose_and_basis(pos, rot, wx, wy, wz);
    Matrix4 m;
    m.m[0] = wx.x;
    m.m[1] = wx.y;
    m.m[2] = wx.z;
    m.m[3] = 0.0f;
    m.m[4] = wy.x;
    m.m[5] = wy.y;
    m.m[6] = wy.z;
    m.m[7] = 0.0f;
    m.m[8] = wz.x;
    m.m[9] = wz.y;
    m.m[10] = wz.z;
    m.m[11] = 0.0f;
    m.m[12] = pos.x;
    m.m[13] = pos.y;
    m.m[14] = pos.z;
    m.m[15] = 1.0f;
    return m;
}

Matrix4 transform_world_to_local(const Transform* t) { return transform_local_to_world(t).inverse(); }

namespace {

// 1x1 far-plane Texture2D bound as global _CameraDepthTexture when a camera with DepthTextureMode.Depth has no
// opaque shadow casters (or RADICAL_CAMERA_DEPTH_OPAQUES=0), avoiding RenderTexture tile-buffer/scene-split
// overhead on GXM. When opaque shadow casters are present, a sampleable D32F RenderTexture is rendered instead.
Texture2D* g_camera_depth_texture = nullptr;
RenderTexture* g_camera_depth_rt = nullptr;
gfx::Device* g_camera_depth_rt_dev = nullptr;
bool g_camera_depth_rt_in_use = false;
bool g_camera_depth_logged = false;
bool g_camera_depth_opaques_logged = false;
bool g_shadow_caster_warned = false;

void release_camera_depth_rt_for_device_change() {
    if (g_camera_depth_rt) g_camera_depth_rt->release();
    g_camera_depth_rt_dev = nullptr;
}

bool camera_depth_opaques_enabled() {
    static int on = -1;
    if (on < 0) {
        on = env_switch("RADICAL_CAMERA_DEPTH_OPAQUES", true) ? 1 : 0;
        if (!on) RLOG("render", "camera depth opaque pass off (RADICAL_CAMERA_DEPTH_OPAQUES=0)");
    }
    return on != 0;
}

class ScopedCameraDepthTexture;
ScopedCameraDepthTexture* g_depth_scope_top = nullptr;

bool camera_has_opaque_shadow_casters(Camera* cam, const std::vector<Item>& items, const Material** first_mat = nullptr) {
    if (!cam) return false;
    static std::vector<const Material*> seen_mats;
    seen_mats.clear();
    auto check_m = [&](const Material* m) -> bool {
        if (!m || m->is_destroyed() || m->queue() > 2500) return false;
        for (const Material* s : seen_mats)
            if (s == m) return false;
        seen_mats.push_back(m);
        if (detail::material_has_opaque_shadow_caster(m)) {
            if (first_mat) *first_mat = m;
            return true;
        }
        return false;
    };
    for (const Item& it : items) {
        if (!it.q || it.q->quad_data || it.q->cast_shadows == 3) continue;
        if (check_m(it.q->material)) return true;
    }
    const uint32_t mask = cam->culling_mask;
    if (mask == 0) return false;
    auto check_renderer = [&](const Renderer* mr) -> bool {
        if (!mr || mr->is_destroyed() || mr->destroying || !mr->enabled || mr->force_rendering_off ||
            mr->shadow_casting_mode == 3 || !mr->game_object || mr->game_object->is_destroyed() ||
            mr->game_object->destroying || !mr->game_object->active_in_hierarchy())
            return false;
        const size_t n = mr->material_count();
        for (size_t i = 0; i < n; i++) {
            if (check_m(mr->active_material(i))) return true;
        }
        return false;
    };
    if (detail::g_cull_visible_list && detail::g_cull_visible_cam == cam) {
        for (const Drawable& d : *detail::g_cull_visible_list) {
            if (d.primary_mesh() && check_renderer(static_cast<const Renderer*>(d.obj))) return true;
        }
        return false;
    }
    static std::vector<Renderer*> active_buf;
    detail::g_active_meshes.collect_in_mask(mask, active_buf);
    for (Renderer* r : active_buf) {
        if (check_renderer(r)) return true;
    }
    return false;
}

void warn_opaque_shadow_casters(Camera* cam, const Material* first_mat) {
    if (g_shadow_caster_warned || !cam || !first_mat) return;
    RWARN("render", "camera %s wants a depth texture and draws opaque shadow casters (%s): they aren't "
          "in it, it holds the far plane",
          cam->game_object ? cam->game_object->name.c_str() : "?", first_mat->name.c_str());
    g_shadow_caster_warned = true;
}

RenderTexture* acquire_camera_depth_rt(gfx::Device* dev, int width, int height, bool& out_shared,
                                       RenderTexture*& out_owned) {
    out_shared = false;
    out_owned = nullptr;
    if (!dev) return nullptr;
    const int max_side = std::max(1, dev->max_texture_side());
    const int w = std::clamp(width, 1, max_side);
    const int h = std::clamp(height, 1, max_side);
    RenderTexture* rt = nullptr;
    if (!g_camera_depth_rt_in_use) {
        if (!g_camera_depth_rt) {
            g_camera_depth_rt = new RenderTexture();
            g_camera_depth_rt->name = "_CameraDepthTexture";
            g_camera_depth_rt->managed_class = render_classes().render_texture;
            g_camera_depth_rt->hide_flags = 61;  // HideAndDontSave
            g_camera_depth_rt->color_format = fmt::None;
            g_camera_depth_rt->depth_format = fmt::D32_SFloat;
            g_camera_depth_rt->sample_depth = true;
            g_camera_depth_rt->filter = 0;  // Point
            g_camera_depth_rt->wrap_u = 1;  // Clamp
            g_camera_depth_rt->wrap_v = 1;  // Clamp
            g_camera_depth_rt_dev = dev;
        } else if (g_camera_depth_rt_dev != dev) {
            g_camera_depth_rt->release();
            g_camera_depth_rt_dev = dev;
        }
        rt = g_camera_depth_rt;
        out_shared = true;
    } else {
        rt = new RenderTexture();
        rt->name = "_CameraDepthTexture";
        rt->managed_class = render_classes().render_texture;
        rt->hide_flags = 61;
        rt->color_format = fmt::None;
        rt->depth_format = fmt::D32_SFloat;
        rt->sample_depth = true;
        rt->filter = 0;
        rt->wrap_u = 1;
        rt->wrap_v = 1;
        out_owned = rt;
    }
    const bool size_changed = (rt->width != w || rt->height != h);
    if (size_changed && rt->depth) rt->release();
    rt->width = w;
    rt->height = h;
    rt->color_format = fmt::None;
    rt->depth_format = fmt::D32_SFloat;
    rt->sample_depth = true;
    rt->filter = 0;
    rt->wrap_u = 1;
    rt->wrap_v = 1;
    if (rt->released || !rt->attachments_ready()) {
        if (!rt->create_on(dev, false, true) || !rt->depth || !rt->depth->desc.sample_depth) {
            if (out_owned) {
                out_owned->release();
                retire_object(out_owned);
                out_owned = nullptr;
            }
            out_shared = false;
            return nullptr;
        }
    }
    return rt;
}

Texture2D* camera_depth_far_texture() {
    gfx::Device* dev = device();
    if (!dev) return nullptr;
    if (g_camera_depth_texture) {
        return g_camera_depth_texture->gpu() ? g_camera_depth_texture : nullptr;
    }
    Texture2D* far = new Texture2D();
    far->name = "_CameraDepthTexture";
    far->managed_class = render_classes().texture2d;
    far->hide_flags = 61;  // HideAndDontSave, as the engine's other internal objects
    far->filter = 0;       // Point
    far->wrap_u = 1;       // Clamp
    far->wrap_v = 1;       // Clamp
    const uint32_t pixel = gfx::caps().reversed_z ? 0x00000000u : 0xffffffffu;
    far->reinitialize(1, 1, false, pixel);
    far->readable = false;
    if (!far->gpu() || !far->tex) {
        delete far;
        return nullptr;
    }
    g_camera_depth_texture = far;
    if (!g_camera_depth_logged) {
        g_camera_depth_logged = true;
        RLOG("render", "camera depth texture: the far plane (no opaque shadow casters)");
    }
    return g_camera_depth_texture;
}

// Camera.depthTextureMode Depth: Unity draws the ShadowCaster passes of the camera's opaque objects (queue 2500 and
// below) into _CameraDepthTexture, cleared to the far plane, before the camera's own draw, and scene shaders / image
// effects sample it. When the camera draws no opaque shadow casters (2D sprites are transparent), keep the 1x1
// far-plane Texture2D so 2D scenes pay zero RT/scene-split overhead on GXM. When opaque shadow casters are present
// (and RADICAL_CAMERA_DEPTH_OPAQUES != 0), render them into a sampleable D32F RenderTexture.
//
// RAII-scoped across the camera's draw and image effects (covering early exits and Camera.Render): restores any prior
// global _CameraDepthTexture value when the camera finishes, unless a script overwrote _CameraDepthTexture during the
// camera pass. When no prior entry existed, clears the slot in-place to a null texture (with default ST) rather than
// erasing the key so global_properties().layout_version() stays stable across cameras and frames.
class ScopedCameraDepthTexture {
public:
    ScopedCameraDepthTexture() = default;
    ScopedCameraDepthTexture(const ScopedCameraDepthTexture&) = delete;
    ScopedCameraDepthTexture& operator=(const ScopedCameraDepthTexture&) = delete;
    ~ScopedCameraDepthTexture() { restore(); }

    void bind(Camera* cam, const std::vector<Item>& items, int width, int height) {
        if (active_ || !cam || !(cam->depth_texture_mode & 1)) return;
        const Material* first_caster = nullptr;
        const bool has_casters = camera_has_opaque_shadow_casters(cam, items, &first_caster);
        Texture* chosen = nullptr;
        bool attempted_depth_pass = false;
        if (has_casters && camera_depth_opaques_enabled()) {
            gfx::Device* dev = device();
            bool shared = false;
            RenderTexture* owned = nullptr;
            if (RenderTexture* rt = acquire_camera_depth_rt(dev, width, height, shared, owned)) {
                attempted_depth_pass = true;
                if (detail::render_camera_depth(cam, items, rt->depth.get())) {
                    chosen = rt;
                    if (shared) {
                        g_camera_depth_rt_in_use = true;
                        holds_shared_rt_ = true;
                    } else {
                        own_rt_ = owned;
                    }
                    if (!g_camera_depth_opaques_logged) {
                        g_camera_depth_opaques_logged = true;
                        RLOG("render", "camera depth texture: rendering opaque shadow casters (%dx%d D32F)",
                             rt->width, rt->height);
                    }
                } else if (owned) {
                    owned->release();
                    retire_object(owned);
                }
            }
        }
        if (!chosen) {
            chosen = camera_depth_far_texture();
            if (!chosen) return;
            if (has_casters && !attempted_depth_pass) warn_opaque_shadow_casters(cam, first_caster);
        }
        id_ = property_id("_CameraDepthTexture");
        if (const PropValue* existing = global_properties().find(id_)) {
            had_prev_ = true;
            prev_ = *existing;
        }
        global_properties().set_texture(id_, chosen);
        bound_ = chosen;
        bound_destroyed_ = false;
        active_ = true;
        next_ = g_depth_scope_top;
        g_depth_scope_top = this;
    }

    void restore() {
        if (!active_) return;
        for (ScopedCameraDepthTexture** p = &g_depth_scope_top; *p; p = &(*p)->next_) {
            if (*p == this) {
                *p = next_;
                break;
            }
        }
        next_ = nullptr;
        active_ = false;
        const PropValue* cur = global_properties().find(id_);
        const bool still_ours = cur && cur->type() == PropValue::Type::Texture &&
                                (bound_destroyed_ ? cur->texture() == nullptr : cur->texture() == bound_);
        if (still_ours) {
            if (had_prev_) {
                global_properties().set_value(id_, prev_);
            } else {
                PropValue empty;
                const float default_st[4] = {1.0f, 1.0f, 0.0f, 0.0f};
                empty.set_texture(nullptr, default_st);
                global_properties().set_value(id_, empty);
            }
        }
        if (holds_shared_rt_) {
            g_camera_depth_rt_in_use = false;
            holds_shared_rt_ = false;
        }
        if (own_rt_) {
            RenderTexture* tmp = own_rt_;
            own_rt_ = nullptr;
            tmp->release();
            retire_object(tmp);
        }
        bound_ = nullptr;
        bound_destroyed_ = false;
        had_prev_ = false;
        prev_ = PropValue{};
    }

    void on_forget_texture(Texture* t) {
        if (had_prev_ && prev_.texture() == t) prev_.clear_texture();
        if (bound_ && bound_ == t) {
            bound_ = nullptr;
            bound_destroyed_ = true;
        }
        if (own_rt_ && own_rt_ == t) own_rt_ = nullptr;
    }

    template <typename Fn>
    void on_forget_textures(Fn&& gone) {
        if (had_prev_ && gone(prev_.texture())) prev_.clear_texture();
        if (bound_ && gone(bound_)) {
            bound_ = nullptr;
            bound_destroyed_ = true;
        }
        if (own_rt_ && gone(own_rt_)) own_rt_ = nullptr;
    }

    ScopedCameraDepthTexture* next() const { return next_; }

private:
    int32_t id_ = 0;
    Texture* bound_ = nullptr;
    RenderTexture* own_rt_ = nullptr;
    bool holds_shared_rt_ = false;
    bool active_ = false;
    bool bound_destroyed_ = false;
    bool had_prev_ = false;
    PropValue prev_{};
    ScopedCameraDepthTexture* next_ = nullptr;
};

void end_of_camera(Camera* cam) {
    g_legacy_shadow = {};
    g_legacy_spot_shadow = {};
    g_legacy_point_shadows = {};
    // Items for this camera are drawn once.
    g_queue.erase(std::remove_if(g_queue.begin(), g_queue.end(), [&](const Queued& q) { return q.camera == cam; }),
                  g_queue.end());
}

// Whether any drawable visible to `cam` will actually allocate Legacy Deferred prepass scratch
// targets (normals and/or light buffer). When every PrePassFinal shader on the camera runs in
// single-pass mode (sampling neither _LightBuffer nor _CameraNormalsTexture), or no realtime lights
// and no normals-sampling shaders are present, skipping retain_depth keeps the depth buffer on-chip
// on tile-based GPUs (Vita GXM) with zero ForceStore/ForceLoad memory traffic.
bool camera_needs_legacy_prepass_targets(const Camera* cam, const std::vector<Item>& items,
                                         bool allow_visible_list = true) {
    if (!cam || cam->rendering_path != Camera::DeferredLighting || cam->orthographic) return false;
    const bool want_hdr = camera_effect_format(cam) != fmt::R8G8B8A8_UNorm;
    const bool has_lights = lighting_matters(1);
    const bool has_any_lm = !lightmaps().empty();

    // Generation-cleared flat open-addressed hash set of (Material*, lm_mask) checked in this call.
    // Keying on the 3-bit lightmap keyword mask collapses all atlases with the same mode into one lookup.
    struct SeenSlot {
        uint32_t gen = 0;
        const Material* mat = nullptr;
        uint8_t lm_mask = 0;
    };
    struct SeenSet {
        std::vector<SeenSlot> slots;
        uint32_t gen = 0;
        uint32_t count = 0;

        void reset() {
            if (slots.empty()) slots.resize(128);
            if (++gen == 0) {
                std::fill(slots.begin(), slots.end(), SeenSlot{});
                gen = 1;
            }
            count = 0;
        }

        static size_t hash_key(const Material* m, uint8_t lm) {
            uint64_t h = uintptr_t(m) * 11400714819323198485ull ^ (uint64_t(lm) * 2654435761ull);
            return size_t(h ^ (h >> 33));
        }

        // Returns true if newly inserted; false if already present.
        bool insert(const Material* m, uint8_t lm) {
            if ((count + 1) * 2 >= slots.size()) {
                std::vector<SeenSlot> old = std::move(slots);
                slots.assign(old.size() * 2, SeenSlot{});
                const uint32_t old_gen = gen;
                gen = 1;
                const size_t nmask = slots.size() - 1;
                for (const SeenSlot& s : old) {
                    if (s.gen != old_gen) continue;
                    size_t idx = hash_key(s.mat, s.lm_mask) & nmask;
                    while (slots[idx].gen == gen) idx = (idx + 1) & nmask;
                    slots[idx] = {gen, s.mat, s.lm_mask};
                }
            }
            const size_t mask = slots.size() - 1;
            size_t idx = hash_key(m, lm) & mask;
            for (;;) {
                SeenSlot& s = slots[idx];
                if (s.gen != gen) {
                    s = {gen, m, lm};
                    ++count;
                    return true;
                }
                if (s.mat == m && s.lm_mask == lm) return false;
                idx = (idx + 1) & mask;
            }
        }
    };
    static SeenSet seen;
    seen.reset();
    const Material* last_m = nullptr;
    uint8_t last_lm = 0xFFu;

    auto check_mat = [&](const Material* m, const Renderer* r) -> bool {
        if (!m || m->is_destroyed() || m->queue() > 2500) return false;
        const uint8_t lm_mask = (has_any_lm && r) ? baked_lightmap_mask(r) : 0u;
        if (m == last_m && lm_mask == last_lm) return false;
        last_m = m;
        last_lm = lm_mask;
        if (!seen.insert(m, lm_mask)) return false;
        return detail::material_needs_legacy_prepass_targets_mask(m, lm_mask, want_hdr, has_lights);
    };

    for (const Item& it : items) {
        if (!it.q || it.q->quad_data || it.q->cast_shadows == 3) continue;
        if (check_mat(it.q->material, nullptr)) return true;
    }
    const uint32_t mask = cam->culling_mask;
    if (mask == 0) return false;

    // Fast path (render_frame_cameras): inspect only renderers that survived frustum culling for `cam`.
    if (allow_visible_list && detail::g_cull_visible_list && detail::g_cull_visible_cam == cam) {
        for (const Drawable& d : *detail::g_cull_visible_list) {
            if (d.primary_mesh()) {
                const auto* r = static_cast<const Renderer*>(d.obj);
                if (!r || r->is_destroyed() || !r->enabled || r->force_rendering_off || r->shadow_casting_mode == 3)
                    continue;
                const size_t n = r->material_count();
                if (n == 1) {
                    if (!d.transparent && check_mat(r->active_material_0(), r)) return true;
                    continue;
                }
                for (size_t i = 0; i < n; ++i) {
                    if (check_mat(r->active_material(i), r)) return true;
                }
            } else if (d.kind == Drawable::ParticleR) {
                if (d.transparent) continue;
                const auto* pr = static_cast<const Renderer*>(d.obj);
                if (!pr || pr->is_destroyed() || !pr->enabled || pr->force_rendering_off || pr->shadow_casting_mode == 3) continue;
                if (check_mat(pr->active_material_0(), pr)) return true;
            }
        }
        return false;
    }

    // Fallback (Camera.Render / pre-cull): scan active-only layer-bucketed mesh renderers + nonempty particles.
    static std::vector<Renderer*> active_buf;
    detail::g_active_meshes.collect_in_mask(mask, active_buf);
    for (Renderer* r : active_buf) {
        if (!r->enabled || r->force_rendering_off || r->shadow_casting_mode == 3 || r->is_destroyed()) continue;
        const size_t n = r->material_count();
        for (size_t i = 0; i < n; ++i) {
            if (check_mat(r->active_material(i), r)) return true;
        }
    }
    for (particles::ParticleSystem* ps : particles::nonempty_systems()) {
        if (!ps || ps->is_destroyed() || ps->particles.empty()) continue;
        GameObject* go = ps->game_object;
        if (!go || go->is_destroyed() || go->persistent_asset || !go->active_in_hierarchy()) continue;
        if (!((mask >> (go->layer & 31)) & 1u)) continue;
        auto* pr = particles::renderer_of(ps);
        if (!pr || pr->is_destroyed() || !pr->enabled || pr->force_rendering_off || pr->render_mode == 5 ||
            pr->shadow_casting_mode == 3 || pr->persistent_asset)
            continue;
        if (check_mat(pr->active_material_0(), pr)) return true;
    }
    return false;
}

float render_scale() {
    static bool parsed = false;
    static float scale = 1.0f;
    if (!parsed) {
        parsed = true;
        scale = parse_render_scale(std::getenv("RADICAL_RENDER_SCALE"));
        if (scale < 1.0f) RLOG("render", "RADICAL_RENDER_SCALE=%.3f", scale);
    }
    return scale;
}

// The sky is a direction field. Draw the inside of a unit cube with the camera's rotation and lens, independent
// of its position and clip distances. Keep the modified matrices local to this draw, including for Camera.Render.
void draw_skybox(gfx::Device* dev, const Camera* cam) {
    Material* mat = active_render_settings().skybox();
    if (!mat || !mat->shader || mat->shader->is_destroyed() || !mat->shader->data) return;
    const ShaderData& sd = *mat->shader->data;
    const SubShader* sub = sd.active();
    // Six-sided materials need a different pass per face. Leave the background clear for unsupported layouts.
    if (!sub || sub->passes.size() != 1 || light_mode_of(sub->passes.front()) != LightMode::Unlit) return;

    DrawEnv env = make_env(Matrix4::identity());
    CamEnv sky = *env.cam;
    sky.view.at(0, 3) = sky.view.at(1, 3) = sky.view.at(2, 3) = 0;
    sky.has_inv_v = false;
    if (cam->orthographic) {
        const float fov = cam->field_of_view > 0 ? cam->field_of_view : 60.0f;
        sky.proj_gl = Matrix4::perspective(fov, camera_aspect(cam), cam->near_clip, cam->far_clip);
        sky.has_inv_proj_gl = false;
    }
    sky.proj_gpu = gpu_projection(sky.proj_gl, sky.into_texture);
    // D3D reversed Z: z = 0 is the far plane, including when the unit cube crosses the camera's near plane.
    for (int i = 0; i < 4; ++i) sky.proj_gpu.at(2, i) = 0;
    sky.vp = sky.proj_gpu * sky.view;
    static uint64_t g_sky_cam_ver = 1;
    sky.gl_ver = (uint64_t(1) << 63) | (++g_sky_cam_ver);
    env.cam = &sky;

    static constexpr Vector3 cube[] = {
        {-1,-1, 1}, {-1, 1, 1}, { 1, 1, 1}, {-1,-1, 1}, { 1, 1, 1}, { 1,-1, 1},
        { 1,-1,-1}, { 1, 1,-1}, {-1, 1,-1}, { 1,-1,-1}, {-1, 1,-1}, {-1,-1,-1},
        {-1,-1,-1}, {-1, 1,-1}, {-1, 1, 1}, {-1,-1,-1}, {-1, 1, 1}, {-1,-1, 1},
        { 1,-1, 1}, { 1, 1, 1}, { 1, 1,-1}, { 1,-1, 1}, { 1, 1,-1}, { 1,-1,-1},
        {-1, 1, 1}, {-1, 1,-1}, { 1, 1,-1}, {-1, 1, 1}, { 1, 1,-1}, { 1, 1, 1},
        {-1,-1,-1}, {-1,-1, 1}, { 1,-1, 1}, {-1,-1,-1}, { 1,-1, 1}, { 1,-1,-1},
    };
    static gfx::Device* owner = nullptr;
    static std::unique_ptr<gfx::Buffer> vb;
    if (!vb || owner != dev) {
        vb = dev->create_buffer(gfx::BufferKind::Vertex, sizeof cube, cube, gfx::BufferUsage::Static);
        if (!vb) return;
        owner = dev;
    }
    // Single-pass skybox shaders can read the direction from POSITION or TEXCOORD0.
    static const gfx::VertexAttrib attribs[] = {
        {gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 3, 0, 0},
        {gfx::Semantic::TexCoord, 0, gfx::AttribFormat::Float32, 3, 0, 0},
    };
    gfx::DrawCall call;
    call.attribs = attribs;
    call.attrib_count = std::size(attribs);
    call.streams[0] = {vb.get(), sizeof(Vector3), 0};
    call.stream_count = 1;
    call.topology = gfx::Topology::Triangles;
    call.index_count = std::size(cube);
    if (detail::submit_skybox_draw(mat, sky, call)) return;

    PreparedPass pass;
    if (!prepare_pass(sd, sub->passes.front(), {nullptr, &mat->props, &sd}, mat->keywords, env, pass)) return;
    // The PC texture backend only has 2D views. A cubemap sampler cannot use its default 2D texture.
    for (const ProgramVariant* stage : {pass.vs, pass.ps})
        for (const TexBinding& t : stage->textures)
            if (t.dim != 2) return;
    pass.state.zwrite = false;
    submit_pass(pass, call);
}

void clear_camera(gfx::Device* dev, const Camera* cam, bool fresh_depth = false) {
    const float bg[4] = {cam->background.r, cam->background.g, cam->background.b, cam->background.a};
    const int cf = cam->clear_flags;
    if (cf == 1 || cf == 2) dev->clear(true, bg, true, 0.0f, true, 0);
    else if (cf == 3 || fresh_depth) dev->clear(false, bg, true, 0.0f, true, 0);
    if (cf == 1) draw_skybox(dev, cam);
}

int64_t g_active_frame_stamp = 0;

}  // namespace

void render_camera_scene(Camera* cam) {
    sync_deferred_blit_for_draw();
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
                       ? fast_object_cast<RenderTexture>(cam->target_texture)
                       : nullptr;
    begin_camera_lighting();
    std::vector<Item> items = resolve_queue(cam);
    ScopedCameraDepthTexture depth_scope;
    g_active = target;
    bind_device_target(target);
    const bool need_prepass = camera_needs_legacy_prepass_targets(cam, items, /*allow_visible_list=*/false);
    if (need_prepass) dev->retain_depth(target ? target->depth.get() : dev->backbuffer_depth());
    const Rect cam_pr = camera_pixel_rect(cam);
    set_pixel_viewport(cam_pr);
    depth_scope.bind(cam, items, std::max(1, int(cam_pr.width)), std::max(1, int(cam_pr.height)));
    if (need_prepass) {
        render_legacy_shadow(cam, items);
    } else {
#ifndef __vita__
        render_forward_shadows(cam, items);
#endif
        g_legacy_shadow = {};
        g_legacy_spot_shadow = {};
        g_legacy_point_shadows = {};
    }
    g_gl.view = camera_world_to_camera(cam);
    g_gl.proj = camera_projection(cam);
    g_gl.world = Matrix4::identity();
    touch_gl();
    clear_camera(dev, cam);
    draw_items(cam, items);
    render_camera_scene_components(cam, g_active_frame_stamp > 0 ? g_active_frame_stamp : -1, nullptr, &need_prepass);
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

// Visibility and sort order belong to culling, but the camera view is built after
// OnPreRender. Bring its visible geometry to the same point in time before the
// first depth or shadow submission. Never refresh a slot between draw passes.
static void refresh_visible_worlds(const Camera* cam) {
    using detail::Drawable;
    auto* tc = detail::g_cull_visible_tcache;
    if (!tc || detail::g_cull_visible_cam != cam) return;
    tc->invalidate_checked_stamp();
    if (!tc->invalidated_in_pass || !detail::g_cull_visible_list) return;
    for (const auto& d : *detail::g_cull_visible_list) {
        if (d.kind != Drawable::MeshR && d.kind != Drawable::SpriteR && d.kind != Drawable::ShapeR) continue;
        // Static geometry may use the identity sentinel. Split queues share their primary slot.
        if (d.world_idx == detail::TransformWorldCache::kInvalid || d.extra_queue) continue;
        const auto* r = static_cast<const Renderer*>(d.obj);
        if (r->is_destroyed() || r->destroying || !r->game_object || r->game_object->is_destroyed()) continue;
        // Reacquire the live transform, since callbacks may have destroyed or replaced it.
        const auto* t = r->render_transform();
        if (t && tc->lookup_slot(t) == d.world_idx) tc->resolve_idx(t);
    }
}

void render_frame_cameras(const std::vector<Camera*>& cameras, const CameraHooks& hooks, const std::string& where) {
    static int64_t g_render_frame_stamp = 0;
    const int64_t particle_bounds_stamp = ++g_render_frame_stamp;
    struct ScopedFrameStamp {
        int64_t prev;
        explicit ScopedFrameStamp(int64_t s) : prev(g_active_frame_stamp) { g_active_frame_stamp = s; }
        ~ScopedFrameStamp() { g_active_frame_stamp = prev; }
    } frame_stamp_guard(particle_bounds_stamp);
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
    for (Camera* c : cameras) {
        if (c && !c->is_destroyed()) {
            if (c->enable_order == 0 && camera_is_active_and_enabled(c)) sync_camera_enable_order(c);
            cams.push_back(c);
        }
    }
    std::stable_sort(cams.begin(), cams.end(), [](const Camera* a, const Camera* b) {
        bool ta = a->target_texture != nullptr && !a->target_texture->is_destroyed();
        bool tb = b->target_texture != nullptr && !b->target_texture->is_destroyed();
        if (ta != tb) return ta;
        return camera_depth_order_less(a, b);
    });
    if (g_render_probe_hooks.before_cameras) g_render_probe_hooks.before_cameras(cams);
    if (dev && dev->gpu_profiling()) dev->gpu_frame_begin(g_frame);
    if (gfx::gpu_cost::enabled()) gfx::gpu_cost::begin_frame(g_frame);
    RenderTexture* saved_active = g_active;
    auto live_camera = [](Camera* c) {
        return c && !c->is_destroyed() && c->enabled && c->game_object && !c->game_object->is_destroyed() &&
               player::active_in_hierarchy(c->game_object);
    };
    auto live_target = [](Camera* c) -> RenderTexture* {
        if (!c || c->is_destroyed() || !c->target_texture || c->target_texture->is_destroyed()) return nullptr;
        return fast_object_cast<RenderTexture>(c->target_texture);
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
            static profile::Counter* const c_resolve = profile::counter("render: final_resolve");
            std::optional<profile::Scope> sc_resolve;
            if (profile::enabled()) sc_resolve.emplace(c_resolve);
            // Clear g_current around the flush so blit_quad writes the full back buffer, not the incoming camera's rect.
            Camera* saved_cur = g_current;
            g_current = nullptr;
            touch_gl();
            {
                if (dev && dev->gpu_profiling()) dev->gpu_set_pass_label("FinalResolve");
                if (gfx::gpu_cost::enabled()) gfx::gpu_cost::set_label("FinalResolve");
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
        if (hooks.pre_cull) {
            static profile::Counter* const c_cam_hooks = profile::counter("render: camera_hooks");
            std::optional<profile::Scope> sc;
            if (profile::enabled()) sc.emplace(c_cam_hooks);
            hooks.pre_cull(cam);
        }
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
        bool fresh_depth = false;
        bool clears_color = false;
        Rect cam_pr{};
        bool full_screen = false;
        bool camera_gone = false;
        std::vector<Item> items;
        std::optional<gfx::ScopedGpuStage> gpu_scene_stage;
        ScopedCameraDepthTexture depth_scope;
        bool cam_need_prepass = true;
        const std::function<bool()> prepare = [&]() -> bool {
            if (hooks.pre_render) {
                static profile::Counter* const c_cam_hooks = profile::counter("render: camera_hooks");
                std::optional<profile::Scope> sc;
                if (profile::enabled()) sc.emplace(c_cam_hooks);
                hooks.pre_render(cam);
            }
            if (!live_camera(cam)) {
                camera_gone = true;
                return false;
            }
            refresh_visible_worlds(cam);
            static profile::Counter* const c_cam_setup = profile::counter("render: camera_setup");
            std::optional<profile::Scope> sc_setup;
            if (profile::enabled()) sc_setup.emplace(c_cam_setup);
            effects = hooks.image_effect_count ? hooks.image_effect_count(cam) : 0;
            target = live_target(cam);
            scene = target;
            clears_color = (cam->clear_flags == 1 || cam->clear_flags == 2);
            cam_pr = camera_pixel_rect(cam);
            full_screen = !target && covers_whole_screen(cam_pr);
            const int cam_w = std::max(1, int(cam_pr.width));
            const int cam_h = std::max(1, int(cam_pr.height));
            const float rscale = render_scale();
            const bool scale_camera = (rscale < 1.0f) && !target && !cam->orthographic && blit_material() != nullptr;
            int scaled_w = cam_w, scaled_h = cam_h;
            if (scale_camera) compute_scaled_rt_size(cam_w, cam_h, rscale, 16, scaled_w, scaled_h);
            const bool use_scaled = scale_camera && (scaled_w < cam_w || scaled_h < cam_h);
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
                        const int src_w = use_scaled ? scaled_w : cam_w;
                        const int src_h = use_scaled ? scaled_h : cam_h;
                        src = get_temporary(src_w, src_h, camera_effect_format(cam), fmt::D24_UNorm_S8_UInt, 1, 1, 0, 2, 1);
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
                } else if (use_scaled && clears_color) {
                    src = get_temporary(scaled_w, scaled_h, camera_effect_format(cam), fmt::D24_UNorm_S8_UInt, 1, 1, 0, 2, 1);
                    if (src) {
                        own_src = true;
                        scene = src;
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
#ifndef __vita__
            } else if (effects > 0 && target->color_format != fmt::None && !hdr_through_temporary(cam, target)) {
                // Unity passes the actual camera target to the first effect. Drawing there
                // keeps the whole stack on the same depth/stencil attachment.
                src = target;
#endif
            } else if (effects > 0 || hdr_through_temporary(cam, target)) {
                int w, h;
                camera_target_size(cam, w, h);
                src = get_temporary(w, h, camera_effect_format(cam), fmt::D24_UNorm_S8_UInt, 1, 1, 0, 2, 1);
#ifndef __vita__
                // HDR conversion has separate depth. Nothing must not inherit a pool user's depth.
                fresh_depth = true;
#endif
                own_src = true;
                if (!clears_color) {
                    gfx::ScopedGpuStage gpu_hdr(dev, gfx::Device::GpuStage::HdrCopy);
                    blit(target, src, nullptr, -1);
                }
                scene = src;
            }
            begin_camera_lighting();
            items = resolve_queue(cam);
            sync_deferred_blit_for_draw();
            g_active = scene;
            bind_device_target(scene);
            const bool need_prepass = dev && camera_needs_legacy_prepass_targets(cam, items);
            cam_need_prepass = need_prepass;
            if (need_prepass) dev->retain_depth(scene ? scene->depth.get() : dev->backbuffer_depth());
            // A camera's own effects/HDR/render-scale buffer (`src`) is sized to its pixel rect (scaled when
            // RADICAL_RENDER_SCALE < 1), so drawing covers all of `src`; the back buffer and shared `screen_accum`
            // are screen-sized and use the camera's pixel rect directly.
            const Rect vp_rect = src ? Rect{0, 0, float(src->width), float(src->height)} : cam_pr;
            set_pixel_viewport(vp_rect);
            depth_scope.bind(cam, items, std::max(1, int(vp_rect.width)), std::max(1, int(vp_rect.height)));
            if (need_prepass) {
                sc_setup.reset();
                render_legacy_shadow(cam, items);
                if (profile::enabled()) sc_setup.emplace(c_cam_setup);
            } else {
#ifndef __vita__
                if (dev) render_forward_shadows(cam, items);
#endif
                g_legacy_shadow = {};
                g_legacy_spot_shadow = {};
                g_legacy_point_shadows = {};
            }
            g_gl.view = camera_world_to_camera(cam);
            g_gl.proj = camera_projection(cam);
            g_gl.world = Matrix4::identity();
            touch_gl();
            sc_setup.reset();
            if (dev) {
                if (dev->gpu_profiling())
                    dev->gpu_set_pass_label(cam->game_object && !cam->game_object->name.empty() ? cam->game_object->name.c_str()
                                                                                                : "Camera");
                if (gfx::gpu_cost::enabled())
                    gfx::gpu_cost::set_label(cam->game_object && !cam->game_object->name.empty()
                                                 ? cam->game_object->name.c_str()
                                                 : "Camera");
                gpu_scene_stage.emplace(dev, gfx::Device::GpuStage::SceneDraw);
                {
                    static profile::Counter* const c_clear = profile::counter("render: clear_camera");
                    std::optional<profile::Scope> sc_clear;
                    if (profile::enabled()) sc_clear.emplace(c_clear);
                    clear_camera(dev, cam, fresh_depth);
                }
                if (!items.empty()) {
                    static profile::Counter* const c_draw_items = profile::counter("render: draw_items");
                    profile::Scope sc(c_draw_items);
                    draw_items(cam, items);
                }
            }
            return true;
        };
        if (dev) {
            render_camera_scene_components(cam, particle_bounds_stamp, &prepare, &cam_need_prepass);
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
            static profile::Counter* const c_cam_hooks = profile::counter("render: camera_hooks");
            std::optional<profile::Scope> sc;
            if (profile::enabled()) sc.emplace(c_cam_hooks);
            gfx::ScopedGpuStage gpu_scene(dev, gfx::Device::GpuStage::SceneDraw);
            hooks.render_object(cam);
        }
        if (cam->is_destroyed() || !cam->game_object || cam->game_object->is_destroyed()) {
            if (own_src && src && !src->is_destroyed()) release_temporary(src);
            g_current = nullptr;
            touch_gl();
            continue;
        }
        if (hooks.post_render) {
            static profile::Counter* const c_cam_hooks = profile::counter("render: camera_hooks");
            std::optional<profile::Scope> sc;
            if (profile::enabled()) sc.emplace(c_cam_hooks);
            hooks.post_render(cam);
        }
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
            RenderTexture* copy_back = nullptr;
            if (effects == 1 && final_out == src) {
                // A single effect cannot read and write the same target. Longer chains
                // already pass through a temporary before writing to the target.
                copy_back = src;
                final_out = get_temporary(src->width, src->height, src->color_format, fmt::None, 1, 1, 0, 2, 1);
            } else if (consumer) {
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
                            copy_back = screen_accum;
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
            bool src_released = false;
            for (int i = 0; i < effects; i++) {
                if (!in || in->is_destroyed()) break;
                RenderTexture* out = i + 1 < effects
                                         ? get_temporary(in->width, in->height, in->color_format, fmt::None, 1, 1, 0, 2, 1)
                                         : final_out;
                g_active = in;
                bind_device_target(in);
                if (hooks.image_effect) {
                    if (dev && dev->gpu_profiling()) dev->gpu_set_pass_label("PostProcess");
                    if (gfx::gpu_cost::enabled()) gfx::gpu_cost::set_label("PostProcess");
                    gfx::ScopedGpuStage gpu_pp(dev, gfx::Device::GpuStage::PostProcess);
                    hooks.image_effect(cam, i, in, out);
                }
                if (in == src) {
                    if (own_src && !src->is_destroyed()) {
                        release_temporary(src);
                        src_released = true;
                    }
                } else if (!in->is_destroyed()) {
                    release_temporary(in);
                }
                if (cam->is_destroyed() || !cam->game_object || cam->game_object->is_destroyed()) {
                    if (out && out != final_out && !out->is_destroyed()) release_temporary(out);
                    in = nullptr;
                    break;
                }
                in = (out && !out->is_destroyed()) ? out : nullptr;
            }
            if (copy_back) {
                if (!copy_back->is_destroyed() && in && in == final_out && !final_out->is_destroyed()) {
                    if (copy_back == src && g_deferred_blit.src == copy_back && g_deferred_blit.dst == final_out) {
                        // Round-trip identity blit (src -> final_out -> src): both copies cancel out.
                        // Restore logical active target to copy_back (matching blit_quad_rect(final_out, copy_back))
                        // so g_active/g_target_rt never point at the just-released final_out temporary.
                        cancel_deferred_blit();
                        g_active = copy_back;
                        g_target_rt = copy_back;
                        g_target_is_texture = true;
                        g_target_w = copy_back->width;
                        g_target_h = copy_back->height;
                        g_pixel_viewport = {0.0f, 0.0f, float(copy_back->width), float(copy_back->height)};
                        g_device_target_dirty = true;
                        touch_gl();
                        update_deferred_dirty_flag();
                    } else {
                        gfx::ScopedGpuStage gpu_pp(dev, gfx::Device::GpuStage::PostProcess);
                        blit_quad_rect(final_out, copy_back, nullptr, -1, false, 0.0f, 0.0f, 1.0f, 1.0f,
                                       copy_back == src ? nullptr : &cam_pr);
                    }
                }
                if (final_out && !final_out->is_destroyed()) release_temporary(final_out);
            } else if (!final_out) {
                drew_to_backbuffer = true;
            }
            if (own_src && !src_released && src && !src->is_destroyed()) release_temporary(src);
        } else if (own_src && src && !src->is_destroyed()) {
            static profile::Counter* const c_resolve = profile::counter("render: final_resolve");
            std::optional<profile::Scope> sc_resolve;
            if (profile::enabled()) sc_resolve.emplace(c_resolve);
            // An HDR or render-scaled camera without image effects: its scene goes into the target, into the
            // shared screen accumulation buffer (if a later non-clearing camera has effects), or onto the screen.
            if (RenderTexture* t = live_target(cam)) {
                gfx::ScopedGpuStage gpu_hdr(dev, gfx::Device::GpuStage::HdrCopy);
                blit(src, t, nullptr, -1);
            } else if (!cam->target_texture) {
                if (Camera* consumer = screen_accum_consumer(ci + 1)) {
                    int bw = src->width, bh = src->height;
                    camera_target_size(cam, bw, bh);
                    if (!screen_accum || screen_accum->is_destroyed()) {
                        screen_accum =
                            get_temporary(bw, bh, camera_effect_format(consumer), fmt::D24_UNorm_S8_UInt, 1, 1, 0, 2, 1);
                        if (screen_accum && !full_screen) init_temp_from_screen(screen_accum);
                    }
                    if (screen_accum) {
                        gfx::ScopedGpuStage gpu_resolve(dev, gfx::Device::GpuStage::FinalResolve);
                        blit_quad_rect(src, screen_accum, nullptr, -1, false, 0.0f, 0.0f, 1.0f, 1.0f,
                                       full_screen ? nullptr : &cam_pr);
                    } else {
                        gfx::ScopedGpuStage gpu_resolve(dev, gfx::Device::GpuStage::FinalResolve);
                        blit(src, nullptr, nullptr, -1);
                        drew_to_backbuffer = true;
                    }
                } else {
                    gfx::ScopedGpuStage gpu_resolve(dev, gfx::Device::GpuStage::FinalResolve);
                    blit(src, nullptr, nullptr, -1);
                    drew_to_backbuffer = true;
                }
            }
            release_temporary(src);
        }
        g_current = nullptr;
        touch_gl();
    }
    flush_screen_accum();
    flush_deferred_blit();
    if (saved_active && saved_active->is_destroyed()) saved_active = nullptr;
    g_active = saved_active;
    if (dev) {
        static profile::Counter* const c_overlay = profile::counter("render: overlay_canvases");
        profile::Scope sc_ov(c_overlay);
        if (dev->gpu_profiling()) dev->gpu_set_pass_label("UiCanvas");
        if (gfx::gpu_cost::enabled()) gfx::gpu_cost::set_label("UiCanvas");
        gfx::ScopedGpuStage gpu_ui(dev, gfx::Device::GpuStage::UiCanvas);
        render_overlay_canvases();
    }
    if (g_active && g_active->is_destroyed()) g_active = nullptr;
    if (g_device_target_dirty || g_target_rt != g_active || g_target_is_texture != (g_active != nullptr)) {
        bind_device_target(g_active);
    }
    cams.erase(std::remove_if(cams.begin(), cams.end(), [](Camera* c) { return !c || c->is_destroyed(); }), cams.end());
    if (gfx::gpu_cost::enabled()) gfx::gpu_cost::set_label(nullptr);
    if (dev && dev->gpu_profiling()) {
        dev->gpu_set_pass_label(nullptr);
        dev->gpu_frame_end();
    }
    capture_render_shots(cams);
    write_requested_screenshots();
    if (g_render_probe_hooks.after_cameras) g_render_probe_hooks.after_cameras(cams, hooks);
    // Items for no particular camera live for the frame's camera pass; clear them now so anything
    // queued in WaitForEndOfFrame survives to the next frame.
    g_queue.erase(std::remove_if(g_queue.begin(), g_queue.end(), [](const Queued& q) { return q.camera == nullptr; }),
                  g_queue.end());
    (void)where;
}

void present_frame() {
    flush_deferred_blit();
    gfx::Device* dev = device();
    if (dev) {
        static profile::Counter* const c_present = profile::counter("render: present");
        profile::Scope sc_pres(c_present);
        dev->present(player::present_interval());
        player::timing::exclude_from_frame_work(dev->take_present_wait_seconds());
    }
    rings_end_frame(dev);
    geometry::end_frame(g_frame);
    drop_destroyed_references();
    // Temporaries unused for a while give back their memory when idle pool exceeds its budget.
    trim_temporary_pool();
    // RenderTexture.Release() since the frame began: the device textures go now.
    if (g_render_texture_release_pending.exchange(false, std::memory_order_acq_rel)) {
        g_frame_sweep_stats.rt_release_sweeps++;
        for (Object* o : objects_of_class_raw(ClassID::RenderTexture)) {
            auto* rt = static_cast<RenderTexture*>(o);
            if (rt && !rt->is_destroyed() && rt->released) {
                rt->release();
                rt->released = false;
            }
        }
    }
    g_frame++;
}

void render_frame(const std::vector<Camera*>& cameras, const CameraHooks& hooks, const std::string& where) {
    render_frame_cameras(cameras, hooks, where);
    present_frame();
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

void draw_mesh_now(Mesh* mesh, int submesh, const Matrix4& model, const PropertySheet* override_props) {
    render_counters().draw_mesh_now++;
    if (!g_pass.valid || !mesh || mesh->is_destroyed() || !device()) return;
    sync_deferred_blit_for_draw();
    const SubShader* sub = g_pass.shader->active();
    if (!sub) return;
    Props p{override_props, &g_pass.props, g_pass.shader.get()};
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

void blit(Texture* src, RenderTexture* dst, Material* mat, int pass, Vector2 scale, Vector2 offset) {
    blit_quad_rect(src, dst, mat, pass, false, offset.x, offset.y, offset.x + scale.x, offset.y + scale.y, nullptr);
}

namespace {
// Graphics.Blit's quad; flip_v samples the source upside down (a copy of the back buffer, which is stored the other
// way up from what a render texture holds). (u0, v0)-(u1, v1) selects a sub-rect of src in Unity UV coordinates
// (origin bottom-left); dst_vp, when set, restricts the destination viewport.
void blit_quad_rect(Texture* src, RenderTexture* dst, Material* mat, int pass, bool flip_v,
                    float u0, float v0, float u1, float v1, const Rect* dst_vp) {
    if (src && src->is_destroyed()) src = nullptr;
    if (dst && dst->is_destroyed()) dst = nullptr;
    if (!g_flushing_deferred_blit && can_defer_identity_blit(src, dst, mat, pass, flip_v, u0, v0, u1, v1, dst_vp)) {
        auto* src_rt = fast_object_cast<RenderTexture>(src);
        if (g_deferred_blit.active()) {
            if (g_deferred_blit.dst == dst && g_deferred_blit.dst != src_rt) {
                cancel_deferred_blit();
            } else {
                flush_deferred_blit();
            }
        }
        g_deferred_blit = {src_rt, dst};
        g_active = dst;
        g_target_rt = dst;
        g_target_is_texture = true;
        g_target_w = dst->width;
        g_target_h = dst->height;
        g_pixel_viewport = {0.0f, 0.0f, float(dst->width), float(dst->height)};
        g_device_target_dirty = true;
        g_blit_elision_stats.deferred++;
        touch_gl();
        update_deferred_dirty_flag();
        return;
    }
    if (!g_flushing_deferred_blit && g_deferred_blit.active()) {
        const bool full_overwrite = mat == nullptr && (pass == -1 || pass == 0) && dst_vp == nullptr &&
                                    dst == g_deferred_blit.dst && src != g_deferred_blit.dst &&
                                    !transient_overrides_active() && device() && blit_material_usable();
        if (full_overwrite) {
            cancel_deferred_blit();
        } else {
            flush_deferred_blit();
        }
    }
    if (!mat) mat = blit_material();
    gfx::Device* dev = device();
    if (!mat || mat->is_destroyed() || !mat->shader || mat->shader->is_destroyed() || !mat->shader->data || !dev)
        return;
    // Graphics.Blit sets the material's main texture to the source.
    mat->props.set_texture(builtins().main_tex, src);
    note_anim_target_write(mat, AnimWriteDomain::Material, false);
    set_active_target(dst);
    if (dst_vp) set_pixel_viewport(*dst_vp);
    else if (!dst && g_current) set_pixel_viewport(camera_pixel_rect(g_current));

    const bool full_uv = (u0 == 0.0f && v0 == 0.0f && u1 == 1.0f && v1 == 1.0f);
    gfx::Buffer* vb = nullptr;
    if (full_uv) {
        vb = blit_full_quad_vb(dev, flip_v);
    } else {
        const float tv0 = flip_v ? (1.0f - v0) : v0, tv1 = flip_v ? (1.0f - v1) : v1;
        const ImmVertex verts[6] = {
            {{0, 0, 0.1f}, {u0, tv0, 0}, {1, 1, 1, 1}}, {{0, 1, 0.1f}, {u0, tv1, 0}, {1, 1, 1, 1}},
            {{1, 1, 0.1f}, {u1, tv1, 0}, {1, 1, 1, 1}}, {{0, 0, 0.1f}, {u0, tv0, 0}, {1, 1, 1, 1}},
            {{1, 1, 0.1f}, {u1, tv1, 0}, {1, 1, 1, 1}}, {{1, 0, 0.1f}, {u1, tv0, 0}, {1, 1, 1, 1}},
        };
        if (ensure_imm_vb(dev, sizeof(verts)) && dev->update_buffer(imm_vb_state().imm_vb.get(), verts, sizeof(verts))) {
            vb = imm_vb_state().imm_vb.get();
        }
    }
    if (vb) {
        gfx::DrawCall call;
        call.attribs = kImmVertexAttribs;
        call.attrib_count = 3;
        call.streams[0] = {vb, uint32_t(sizeof(ImmVertex)), 0};
        call.stream_count = 1;
        call.topology = gfx::Topology::Triangles;
        call.index_count = 6;
        if (detail::try_submit_blit_pass_plan(mat, pass, call)) return;
    }

    MatrixState saved = g_gl;
    g_gl.view = Matrix4::identity();
    g_gl.world = Matrix4::identity();
    g_gl.proj = Matrix4::ortho(0, 1, 0, 1, -1, 100);
    touch_gl();
    const float tv0 = flip_v ? (1.0f - v0) : v0, tv1 = flip_v ? (1.0f - v1) : v1;
    const ImmVertex verts[6] = {
        {{0, 0, 0.1f}, {u0, tv0, 0}, {1, 1, 1, 1}}, {{0, 1, 0.1f}, {u0, tv1, 0}, {1, 1, 1, 1}}, {{1, 1, 0.1f}, {u1, tv1, 0}, {1, 1, 1, 1}},
        {{0, 0, 0.1f}, {u0, tv0, 0}, {1, 1, 1, 1}}, {{1, 1, 0.1f}, {u1, tv1, 0}, {1, 1, 1, 1}}, {{1, 0, 0.1f}, {u1, tv0, 0}, {1, 1, 1, 1}},
    };
    Props p{nullptr, &mat->props, mat->shader->data.get()};
    draw_immediate_raw(verts, 6, uint32_t(sizeof(ImmVertex)), kImmVertexAttribs, 3, gfx::Topology::Triangles,
                       *mat->shader->data, pass, p, mat->keywords, Matrix4::identity());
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
    sync_deferred_blit_for_draw();
    static const int32_t blur_offsets = property_id("_BlurOffsets");
    if (count > 0) {
        const float bo[4] = {offsets[0].x, offsets[0].y, 0.0f, 0.0f};
        mat->props.set_vector(blur_offsets, bo);
        note_anim_target_write(mat, AnimWriteDomain::Material, false);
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
                const MaterialPropertyBlock* props, int cast_shadows, bool receive_shadows) {
    render_counters().draw_mesh++;
    if (!mesh || mesh->is_destroyed() || !mat || mat->is_destroyed()) return;
    if (cam && cam->is_destroyed()) return;
    Queued q{};
    q.mesh = mesh;
    q.submesh = submesh;
    q.cast_shadows = cast_shadows;
    q.receive_shadows = receive_shadows;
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
    sync_deferred_blit_for_draw();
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
    sync_deferred_blit_for_draw();
    bind_device_target(g_active);
    const float rgba[4] = {c.r, c.g, c.b, c.a};
    dev->clear(color, rgba, depth, 1.0f - z, depth, 0);
}

void gl_begin(int mode) {
    g_imm.clear();
    g_imm_mode = mode;
}

void gl_vertex(float x, float y, float z) {
    GLVertex v = g_imm_current;
    v.pos[0] = x;
    v.pos[1] = y;
    v.pos[2] = z;
    g_imm.push_back(v);
}

void gl_texcoord(float x, float y, float z) {
    for (int unit = 0; unit < kGLTexCoords; ++unit) gl_multi_texcoord(unit, x, y, z);
}

void gl_multi_texcoord(int unit, float x, float y, float z) {
    if (unit < 0 || unit >= kGLTexCoords) return;
    float* uv = g_imm_current.uv[unit];
    uv[0] = x;
    uv[1] = y;
    uv[2] = z;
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
    std::vector<GLVertex> out;
    const std::vector<GLVertex>* tris = &g_imm;
    gfx::Topology topo = gfx::Topology::Triangles;
    switch (g_imm_mode) {
        case 7:  // QUADS
            out.reserve((g_imm.size() / 4) * 6);
            for (size_t i = 0; i + 3 < g_imm.size(); i += 4)
                for (size_t k : {0, 1, 2, 0, 2, 3}) out.push_back(g_imm[i + k]);
            tris = &out;
            break;
        case 5:  // TRIANGLE_STRIP
            if (g_imm.size() >= 3) out.reserve((g_imm.size() - 2) * 3);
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
    sync_deferred_blit_for_draw();
    bind_device_target(g_active);
    Props p{nullptr, &g_pass.props, g_pass.shader.get()};
    gfx::VertexAttrib attrs[2 + kGLTexCoords] = {
        {gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 3, 0, offsetof(GLVertex, pos)},
        {gfx::Semantic::Color, 0, gfx::AttribFormat::Float32, 4, 0, offsetof(GLVertex, color)},
    };
    for (uint8_t unit = 0; unit < kGLTexCoords; ++unit) {
        const auto offset = offsetof(GLVertex, uv) + unit * sizeof(GLVertex::uv[0]);
        attrs[2 + unit] = {gfx::Semantic::TexCoord, unit, gfx::AttribFormat::Float32, 3, 0, uint16_t(offset)};
    }
    draw_immediate_raw(tris->data(), uint32_t(tris->size()), sizeof(GLVertex), attrs, 2 + kGLTexCoords, topo,
                       *g_pass.shader, g_pass.pass, p, g_pass.keywords, g_gl.world);
    g_imm.clear();
    g_imm_mode = -1;
}

void gl_viewport(const Rect& pixel_rect) {
    sync_deferred_blit_for_draw();
    set_pixel_viewport(pixel_rect);
}

// --- read-back and temporaries -----------------------------------------------------------------

bool read_back(RenderTexture* rt, int x, int y, int w, int h, std::vector<uint8_t>& rgba) {
    gfx::Device* dev = device();
    if (!dev) return false;
    if (rt) {
        if (g_deferred_blit.dst == rt) flush_deferred_blit();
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
            rt->depth_format != depth_format || rt->msaa != msaa || rt->mip_count != mips ||
            rt->dimension != dimension || rt->volume_depth != volume_depth || rt->creation_flags != flags)
            continue;
        // GetTemporary resets sampling on every checkout, even when it returns the
        // same object. A previous blit may have changed any of these settings.
        if (rt->wrap_u != 1 || rt->wrap_v != 1 || rt->filter != 1 || rt->aniso != 0 || rt->mip_bias != 0) {
            rt->wrap_u = rt->wrap_v = 1;
            rt->filter = 1;
            rt->aniso = 0;
            rt->mip_bias = 0;
            bump_render_texture_state_generation();
        }
        rt->temporary_in_use = true;
        rt->temporary_last_used = g_frame;
        return rt;
    }
    auto* rt = new RenderTexture();
    rt->name = "TempBuffer " + std::to_string(g_temporaries.size() + 1) + " " + std::to_string(w) + "x" + std::to_string(h);
    rt->width = w;
    rt->height = h;
    bump_render_texture_state_generation();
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
    rt->aniso = 0;  // Temporary targets opt out of forced anisotropic filtering.
    rt->temporary_in_use = true;
    rt->temporary_last_used = g_frame;
    rt->managed_class = render_classes().render_texture;
    g_temporaries.push_back(rt);
    return rt;
}

void release_temporary(RenderTexture* rt) {
    if (!rt || !rt->temporary) return;
    if (g_deferred_blit.active()) {
        if (g_deferred_blit.src == rt) {
            if (!try_handoff_deferred_blit()) flush_deferred_blit();
        } else if (g_deferred_blit.dst == rt) {
            cancel_deferred_blit();
        }
    }
    rt->buffer_token = 0;
    if (rt->depth) {
        if (gfx::Device* dev = gfx::existing_device()) dev->discard_depth_stencil(rt->depth.get());
    }
    rt->temporary_in_use = false;
    rt->temporary_last_used = g_frame;
}

void forget_temporary(RenderTexture* rt) {
    if (!rt) return;
    on_render_texture_retiring(rt);
    g_temporaries.erase(std::remove(g_temporaries.begin(), g_temporaries.end(), rt), g_temporaries.end());
}

void set_temp_rt_budget_for_test(size_t bytes) { g_temp_rt_budget_override = bytes; }

size_t reclaim_idle_temporaries(size_t bytes_needed, uint64_t min_idle_frames) {
    std::vector<RenderTexture*> idle;
    for (RenderTexture* rt : g_temporaries) {
        if (!rt || rt->temporary_in_use || !rt->created()) continue;
        if (min_idle_frames > 0 && g_frame >= rt->temporary_last_used &&
            uint64_t(g_frame - rt->temporary_last_used) < min_idle_frames)
            continue;
        idle.push_back(rt);
    }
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

void mark_render_texture_released() { g_render_texture_release_pending.store(true, std::memory_order_release); }

FrameSweepStats frame_sweep_stats_for_test() { return g_frame_sweep_stats; }
void reset_frame_sweep_stats_for_test() { g_frame_sweep_stats = FrameSweepStats{}; }

bool is_deferred_blit_dst(const RenderTexture* rt) { return rt && g_deferred_blit.dst == rt; }

void flush_deferred_blit_for(const RenderTexture* rt) {
    if (!rt || g_flushing_deferred_blit || !g_deferred_blit.active()) return;
    if (g_deferred_blit.src == rt || g_deferred_blit.dst == rt) flush_deferred_blit();
}

void on_render_texture_releasing(RenderTexture* rt) {
    if (!rt || g_flushing_deferred_blit || !g_deferred_blit.active()) return;
    if (g_deferred_blit.dst == rt) {
        cancel_deferred_blit();
    } else if (g_deferred_blit.src == rt) {
        if (!(rt->temporary && try_handoff_deferred_blit())) flush_deferred_blit();
    }
}

void on_render_texture_retiring(RenderTexture* rt) {
    if (!rt || g_flushing_deferred_blit || !g_deferred_blit.active()) return;
    if (g_deferred_blit.dst == rt) {
        cancel_deferred_blit();
    } else if (g_deferred_blit.src == rt) {
        if (!try_handoff_deferred_blit(/*allow_retiring_src=*/true))
            flush_deferred_blit(/*allow_retiring_src=*/true);
    }
}

BlitElisionStats blit_elision_stats_for_test() { return g_blit_elision_stats; }
void reset_blit_elision_stats_for_test() { g_blit_elision_stats = BlitElisionStats{}; }

namespace detail {
void flush_deferred_blit_and_sync_target() {
    if (g_flushing_deferred_blit) return;
    if (g_deferred_blit.active()) flush_deferred_blit();
    if (g_device_target_dirty) {
        const Rect saved_vp = g_pixel_viewport;
        RenderTexture* target = (g_target_rt && !g_target_rt->is_destroyed()) ? g_target_rt : nullptr;
        if (g_active && g_active->is_destroyed()) g_active = nullptr;
        bind_device_target(target);
        set_pixel_viewport(saved_vp);
    }
}
}  // namespace detail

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
    const uint64_t cam_gen = class_generation(ClassID::Camera);
    if (cam_gen != g_last_canvas_sweep_camera_gen) {
        g_last_canvas_sweep_camera_gen = cam_gen;
        g_frame_sweep_stats.canvas_camera_sweeps++;
        for (Object* o : objects_of_class_raw(ClassID::Canvas)) {
            auto* c = static_cast<Canvas*>(o);
            if (c->world_camera && c->world_camera->is_destroyed()) c->world_camera = nullptr;
        }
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

bool draw_batching_enabled() { return batching_enabled(); }

bool is_cpu_exact_matrix(const Matrix4& m) { return cpu_exact_matrix(m); }

bool is_cpu_affine_matrix(const Matrix4& m) { return cpu_affine_matrix(m); }

void forget_texture_in_renderer(Texture* t) {
    if (!t) return;
    if (t == g_camera_depth_texture) g_camera_depth_texture = nullptr;
    if (t == g_camera_depth_rt) {
        g_camera_depth_rt = nullptr;
        g_camera_depth_rt_dev = nullptr;
        g_camera_depth_rt_in_use = false;
    }
    for (ScopedCameraDepthTexture* s = g_depth_scope_top; s; s = s->next()) s->on_forget_texture(t);
    g_pass.props.forget_texture(t);
    for (Queued& q : g_queue) {
        if (q.has_props) q.props.forget_texture(t);
        if (q.quad_stand_in == t) q.quad_stand_in = nullptr;
    }
    for (StagedQuad& sq : g_staged_quads) {
        if (sq.q.texture == t) sq.q.texture = nullptr;
    }
}

void forget_textures_in_renderer(const std::vector<const Texture*>& sorted) {
    if (sorted.empty()) return;
    const Texture* lo = sorted.front();
    const Texture* hi = sorted.back();
    const std::less<const Texture*> lt;
    auto gone = [&](const Texture* t) {
        return t && !lt(t, lo) && !lt(hi, t) && std::binary_search(sorted.begin(), sorted.end(), t, lt);
    };
    if (gone(g_camera_depth_texture)) g_camera_depth_texture = nullptr;
    if (gone(g_camera_depth_rt)) {
        g_camera_depth_rt = nullptr;
        g_camera_depth_rt_dev = nullptr;
        g_camera_depth_rt_in_use = false;
    }
    for (ScopedCameraDepthTexture* s = g_depth_scope_top; s; s = s->next()) s->on_forget_textures(gone);
    g_pass.props.forget_textures(sorted);
    for (Queued& q : g_queue) {
        if (q.has_props) q.props.forget_textures(sorted);
        if (gone(q.quad_stand_in)) q.quad_stand_in = nullptr;
    }
    for (StagedQuad& sq : g_staged_quads) {
        if (gone(sq.q.texture)) sq.q.texture = nullptr;
    }
}

bool texture_pending_draw(const gfx::Texture* t) {
    if (!t) return false;
    if (legacy_texture_pending(t)) return true;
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

}  // namespace radical::render

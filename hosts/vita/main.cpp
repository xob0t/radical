// radical_vita: Radical's engine on the PS Vita, with engine-only probes through the GXM backend.
//
// No managed code runs here: the probes drive the engine's own C++ API, as a game's icalls would. They
// name no game. Without game data (the default) they check the device alone; a build can name a game's
// staged _Data folder for the probes that need shaders and clips from it (RADICAL_VITA_PROBE_DATA, below).
// In order:
//
//   device    review checks: the first scene's fence, damaged GXP cache entries, a 32-bit line strip
//   depth     D16, D24S8 and D32F sampling, legacy prepass lighting and four shadow atlas viewports
//   builtin-cg  Radical's built-in Cg programs (render/builtin_cg.cpp) compiled to GXP by SceShaccCg and checked
//             as GXP (docs/vita-shaders.md). By default a few representative programs, in both stages, without
//             keywords, with and without their HAS_ constants. The full sweep (every program under every keyword
//             set, some 280 compiles) runs only when the build asks for it (RADICAL_VITA_PROBE_FULL_CG, below):
//             it keeps the console's compiler busy for minutes, long enough to wedge a real console
//   input     the touch panel's phases and the simulated mouse, driven through the input module
//
// With RADICAL_VITA_PROBE_DATA, also:
//
//   load      the asset database on that _Data folder (globalgamemanagers and its files)
//   shaders   Hidden/BlitCopy from the built-in resources, compiled from its Cg program to GXP and bound
//             by its reflection. A port's Cg programs (tools/vita-engine/build.sh --cg <folder>, packed
//             as app0:cg/) are loaded first
//   texture-pack  texture substitution (render/texture_pack.h) on GXM: the synthetic cases
//             (player/probe_texture_pack.cpp), among them A, B, A, B in one scene under a one-page
//             budget; then, when tools/texture-pack/stage.sh staged a game's pack (and so asked for
//             it: a missing or other pack fails), source 0 becomes a stand-in and every frame is
//             drawn in tiles of a 1024x1024 target from its page and from the source (uploaded as
//             RGBA 4444 when the pages are), in every variant, and compared (texture_pack_check.cpp)
//   atlas     a 1024x1024 page made here, uploaded as a Texture2D
//   scene     sprites of the page as quad meshes queued with Graphics.DrawMesh semantics (batched),
//             rendered by a camera into a 480x272 render texture, then blitted to the 960x544 screen
//             by the main camera's image effect
//   blitcopy  Graphics.Blit without a material into a second 480x272 target, compared texel for texel
//   formats   RGBA4444 and a BC1 texture (swizzled) drawn and read back against expected texels
//   frames    N frames of the scene, timed (CPU work, GPU waits), with memory per heap
//   stencil   gfx::StencilState on GXM: UI.Mask's passes nested, a mid-scene stencil clear, wrap
//             and invert, two-sided state, and a colour target with no depth target
//   paletted  hardware P4_ABGR (NPOT odd width 15x7) and P8_ABGR (NPOT 17x9 + POT swizzled 16x16 + Repeat)
//             drawn 1:1 and read back bit-exact RGBA8
//   audio     a few of the data's clips through the mixer and sceAudioOut
//
// Output: ux0:data/radical-engine/log.txt and PNGs of read-back frames in the same folder.
// Exits when done (Vita3K's quit path may crash after that).
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <initializer_list>
#include <memory>
#include <malloc.h>
#include <string>
#include <vector>

#include "assets/asset_objects.h"
#include "assets/assets.h"
#include "audio/audio.h"
#include "core/det_math.h"
#include "core/det_math_digest.h"
#include "core/log.h"
#include "core/native_thread.h"
#include "core/sha256.h"
#include "core/platform.h"
#include "gfx/gxm/gxm.h"
#include "input/input.h"
#include "player/player.h"
#include "player/probe_texture_pack.h"
#include "render/camera.h"
#include "render/texture_pack.h"
#include "render/texture_pack_file.h"
#include "render/image.h"
#include "render/material.h"
#include "render/objects.h"
#include "render/program_source.h"
#include "render/renderer.h"
#include "serialize/asset_db.h"

using namespace radical;
using namespace radical::render;

// The C heap: most of the application's 256 MiB budget; GXM's LPDDR heap and the kernel
// objects take what's left. A 4096x4096 atlas being decoded needs about 128 MiB here.
extern "C" {
unsigned int _newlib_heap_size_user = 192 * 1024 * 1024;
unsigned int sceUserMainThreadStackSize = 1024 * 1024;

// Every thread gets a usable stack: vitasdk's pthreads default to a few KiB. The engine's own
// threads (core/native_thread.h) don't come through here: they call the kernel past this wrap, with
// the stack they ask for (256 KiB by default).
SceUID __real_sceKernelCreateThread(const char* name, SceKernelThreadEntry entry, int priority, SceSize stack,
                                    SceUInt attr, int affinity, const SceKernelThreadOptParam* option);
SceUID __wrap_sceKernelCreateThread(const char* name, SceKernelThreadEntry entry, int priority, SceSize stack,
                                    SceUInt attr, int affinity, const SceKernelThreadOptParam* option) {
    if (stack < 256 * 1024) stack = 256 * 1024;
    const SceUID uid = __real_sceKernelCreateThread(name, entry, priority, stack, attr, affinity, option);
    if (uid >= 0) platform::note_thread(uid);
    return uid;
}
}

// A game's _Data folder for the data probes, staged inside ux0:radical-data/ (where a safe eboot can read).
// Set at build time: tools/vita-engine/build.sh --data <path> (hosts/vita/vita.cmake). Empty: device probes only.
#ifndef RADICAL_VITA_PROBE_DATA
#define RADICAL_VITA_PROBE_DATA ""
#endif

#ifdef RADICAL_VITA_GPU_BENCH
namespace radical::vita_bench {
bool run_gpu_bench(gfx::Device* dev);
}
#endif
#ifdef RADICAL_VITA_SUBMIT_BENCH
namespace radical::vita_bench {
bool run_submit_bench(gfx::Device* dev);
}
#endif

namespace {

const char* const kData = RADICAL_VITA_PROBE_DATA;
// Every built-in Cg program under every keyword set: tools/vita-engine/build.sh --full-cg. Off by default.
#ifdef RADICAL_VITA_PROBE_FULL_CG
constexpr bool kFullCgSweep = true;
#else
constexpr bool kFullCgSweep = false;
#endif
const char* const kSchemas = "ux0:radical-data/typetrees";
const char* const kCgPrograms = "app0:cg/cg-programs.txt";  // tools/vita-engine/build.sh --cg
const std::string kOut = "ux0:data/radical-engine";
const std::string kTexturePack = "ux0:radical-data/texture-pack";  // tools/texture-pack/stage.sh
const std::string kTexturePackRequest = "ux0:radical-data/texture-pack.request";  // shared staged manifest request
const std::string kTexturePackPinnedRequest = kOut + "/texture-pack.request";     // per-run pinned snapshot (emu.sh)
constexpr int kFrames = 600;
constexpr int kSprites = 240;
constexpr int kTargetW = 480, kTargetH = 272;  // the scene's render texture: half the screen
constexpr int kAtlas = 1024;                    // the page made here
constexpr double kHoldSeconds = 40;  // the run lasts at least this long (tools/vita-engine/emu.sh shots)

int g_pass = 0, g_fail = 0;

void check(bool ok, const std::string& what) {
    (ok ? g_pass : g_fail)++;
    if (ok) RLOG("probe", "PASS %s", what.c_str());
    else RERROR("probe", "FAIL %s", what.c_str());
}

double mib(double b) { return b / 1048576.0; }

void log_memory(const char* when) {
    SceKernelFreeMemorySizeInfo fm;
    std::memset(&fm, 0, sizeof fm);
    fm.size = sizeof fm;
    size_t free_user = 0, free_cdram = 0, free_phycont = 0;
    if (sceKernelGetFreeMemorySize(&fm) >= 0) {
        free_user = gfx::gxm::clamp_kernel_free_bytes(uint32_t(fm.size_user));
        free_cdram = gfx::gxm::clamp_kernel_free_bytes(uint32_t(fm.size_cdram));
        free_phycont = gfx::gxm::clamp_kernel_free_bytes(uint32_t(fm.size_phycont));
    }
    struct mallinfo mi = mallinfo();
    gfx::gxm::MemoryStats g = gfx::gxm::memory_stats();
    RLOG("mem",
         "%s: C heap %.1f MiB used of %.1f MiB taken (of %u MiB); GXM CDRAM %.1f MiB used (peak %.1f) in %.1f MiB of "
         "blocks, LPDDR %.1f MiB used (peak %.1f) in %.1f MiB, fixed %.1f MiB; kernel free: user %.1f MiB, CDRAM %.1f MiB, "
         "phycont %.1f MiB",
         when, mib(mi.uordblks), mib(mi.arena), _newlib_heap_size_user >> 20, mib(g.cdram.used), mib(g.cdram.peak),
         mib(g.cdram.reserved), mib(g.lpddr.used), mib(g.lpddr.peak), mib(g.lpddr.reserved), mib(g.fixed),
         mib(double(free_user)), mib(double(free_cdram)), mib(double(free_phycont)));
}

// Read-back rows come bottom first (Unity's order); PNGs are top first. (What Vita3K needs for
// read-back is inside the GXM backend's read_pixels.)
bool save_png(const std::string& name, RenderTexture* rt, int w, int h, std::vector<uint8_t>* keep = nullptr) {
    std::vector<uint8_t> rgba;
    double t0 = platform::now();
    if (!read_back(rt, 0, 0, w, h, rgba)) {
        check(false, "read back " + name);
        return false;
    }
    double t1 = platform::now();
    std::vector<uint8_t> top(rgba.size());
    size_t row = size_t(w) * 4;
    for (int y = 0; y < h; y++) std::memcpy(&top[size_t(y) * row], &rgba[size_t(h - 1 - y) * row], row);
    bool ok = image::write_png(kOut + "/" + name + ".png", top.data(), w, h);
    size_t nonblack = 0;
    for (size_t i = 0; i < top.size(); i += 4) nonblack += (top[i] | top[i + 1] | top[i + 2]) != 0;
    RLOG("probe", "%s: %dx%d read back in %.1f ms, PNG in %.1f ms, %.1f%% of pixels not black", name.c_str(), w, h,
         (t1 - t0) * 1000, (platform::now() - t1) * 1000, 100.0 * double(nonblack) / double(size_t(w) * h));
    check(ok, "wrote " + kOut + "/" + name + ".png");
    if (keep) *keep = std::move(rgba);
    return ok;
}

Mesh* quad(float hw, float hh, float u0, float v0, float u1, float v1) {
    // Corners right-top, right-bottom, left-top, left-bottom; triangles 0 1 2, 2 1 3.
    auto* m = new Mesh();
    const float v[12] = {hw, hh, 0, hw, -hh, 0, -hw, hh, 0, -hw, -hh, 0};
    const float uv[8] = {u1, v1, u1, v0, u0, v1, u0, v0};
    const uint32_t tri[6] = {0, 1, 2, 2, 1, 3};
    m->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(v), 4, true);
    m->set_channel(4, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(uv), 4);
    m->set_indices(-1, 0, tri, 6, true, 0);
    return m;
}

Matrix4 at(float x, float y, float z, float s = 1) { return Matrix4::trs({x, y, z}, {0, 0, 0, 1}, {s, s, 1}); }

Material* material(const char* shader) {
    Shader* s = find_shader(shader);
    if (!s || !s->data || !s->data->ok) return nullptr;
    auto* m = new Material();
    m->name = shader;
    m->shader = s;
    m->apply_shader_defaults();
    return m;
}

Camera* camera(const char* name, float depth, RenderTexture* target, int clear, Color bg) {
    GameObject* go = player::create_game_object(name);
    go->transform()->local_position = {0, 0, -1};
    auto* cam = new Camera();
    cam->depth = depth;
    cam->orthographic = true;
    cam->orthographic_size = kTargetH / 2.0f;
    cam->clear_flags = clear;
    cam->background = bg;
    cam->target_texture = target;
    go->add_component(cam);
    return cam;
}

struct Scene {
    Texture2D* atlas = nullptr;
    Material* sprite = nullptr;  // Hidden/BlitCopy over the atlas
    Material* blit = nullptr;    // Hidden/BlitCopy for the image effect
    RenderTexture* target = nullptr;  // the render camera's target
    Camera* render_cam = nullptr;
    Camera* main_cam = nullptr;
    std::vector<Mesh*> sprites;
    MaterialPropertyBlock atlas_block;
};

void queue_scene(Scene& s, int frame) {
    // Sprites on a grid that drifts, nearer ones later in the list, as depth-sorted 2D layers.
    const int cols = 20;
    const float half_w = kTargetW / 2.0f, half_h = kTargetH / 2.0f;
    for (int i = 0; i < kSprites; i++) {
        int c = i % cols, r = i / cols;
        float x = -half_w + 12 + float(c) * 24 + float((frame + i * 7) % 40) * 0.5f;
        float y = half_h - 12 - float(r) * 22;
        float z = 50 - float(i) * 0.1f;
        queue_mesh(s.sprites[size_t(i) % s.sprites.size()], 0, at(x, y, z), s.sprite, 0, s.render_cam, &s.atlas_block);
    }
}

CameraHooks hooks(Scene& s) {
    CameraHooks h;
    h.image_effect_count = [&s](Camera* c) { return c == s.main_cam ? 1 : 0; };
    h.image_effect = [&s](Camera*, int, RenderTexture*, RenderTexture* dst) { blit(s.target, dst, s.blit, 0); };
    return h;
}

void draw_frame(Scene& s, int frame) {
    queue_scene(s, frame);
    player::state.frame_count = frame;
    render_frame({s.render_cam, s.main_cam}, hooks(s), "probe");
}

// A BC1 64x64 texture whose 4x4 blocks are each one colour (by block position), drawn 1:1
// into a target and read back: proves the upload's swizzle matches what the GPU reads.
void probe_bc1(Scene& s) {
    const int n = 64, blocks = n / 4;
    std::vector<uint8_t> bc((size_t)blocks * blocks * 8);
    auto rgb565 = [](int r, int g, int b) { return uint16_t(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)); };
    for (int by = 0; by < blocks; by++)
        for (int bx = 0; bx < blocks; bx++) {
            uint8_t* b = &bc[size_t(by * blocks + bx) * 8];
            uint16_t c = rgb565(bx * 16, by * 16, 255 - bx * 8);
            uint16_t c1 = 0;
            std::memcpy(b, &c, 2);
            std::memcpy(b + 2, &c1, 2);
            std::memset(b + 4, 0, 4);  // every texel colour 0
        }
    auto* tex = new Texture2D();
    tex->width = tex->height = n;
    tex->pixel_format = gfx::Format::BC1;
    tex->pixels = bc;
    tex->filter = 0;
    tex->dirty = true;
    auto* rt = new RenderTexture();
    rt->width = rt->height = n;
    rt->filter = 0;
    rt->create();
    blit(tex, rt, nullptr, 0);
    std::vector<uint8_t> px;
    bool read = save_png("formats-bc1", rt, n, n, &px);
    int bad = 0;
    if (read) {
        // Rows of px are bottom first; the texture's row 0 is v = 0, the bottom.
        for (int by = 0; by < blocks; by++)
            for (int bx = 0; bx < blocks; bx++) {
                int x = bx * 4 + 2, y = by * 4 + 2;
                const uint8_t* p = &px[(size_t(y) * n + x) * 4];
                int er = (bx * 16) & 0xf8, eg = (by * 16) & 0xfc, eb = (255 - bx * 8) & 0xf8;
                if (std::abs(p[0] - (er | er >> 5)) > 8 || std::abs(p[1] - (eg | eg >> 6)) > 8 || std::abs(p[2] - (eb | eb >> 5)) > 8)
                    bad++;
            }
    }
    check(read && bad == 0, "BC1 64x64, swizzled upload: " + std::to_string(blocks * blocks - bad) + " of " +
                                std::to_string(blocks * blocks) + " blocks read back in their colour");
    (void)s;
}

// A corner of the atlas page again as RGBA4444 (half the memory): drawn into a target and
// compared with the RGBA8 page's own texels, rounded the same way.
constexpr int kCrop = 256;
void probe_rgba4444(Scene& s, const std::vector<uint8_t>& crop) {
    const int cw = kCrop, ch = kCrop;
    std::vector<uint8_t> packed(size_t(cw) * ch * 2);
    gfx::gxm::pack_rgba4444(crop.data(), size_t(cw) * ch, reinterpret_cast<uint16_t*>(packed.data()));
    auto* tex = new Texture2D();
    tex->width = cw;
    tex->height = ch;
    tex->pixel_format = gfx::Format::RGBA4;
    tex->pixels = packed;
    tex->filter = 0;
    tex->dirty = true;
    auto* rt = new RenderTexture();
    rt->width = cw;
    rt->height = ch;
    rt->filter = 0;
    rt->create();
    blit(tex, rt, nullptr, 0);  // BlitCopy: no blending
    std::vector<uint8_t> px;
    bool read = save_png("formats-rgba4444", rt, cw, ch, &px);
    size_t bad = 0;
    if (read)
        for (size_t i = 0; i < crop.size(); i++) {
            int q = (crop[i] * 15 + 127) / 255 * 17;
            if (std::abs(int(px[i]) - q) > 2) bad++;
        }
    check(read && bad == 0, "RGBA4444 256x256 from the atlas page: " + std::to_string(bad) + " channel values off");
    (void)s;
}

double percentile(std::vector<double> v, double q) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    size_t i = size_t(std::min<double>(double(v.size() - 1), std::floor(q * double(v.size()))));
    return v[i];
}

void probe_audio() {
    // A handful of the data's clips: the first ones it lists.
    serialize::AssetDatabase& db = assets::db();
    std::vector<AudioClip*> clips;
    for (serialize::SerializedFile* f : db.files())
        for (const serialize::ObjectInfo& info : f->objects())
            if (f->object_class_id(info) == 83 && clips.size() < 4)
                if (auto* c = fast_object_cast<AudioClip>(assets::load({f, &info}))) clips.push_back(c);
    audio::Mixer* mx = audio::mixer();
    check(mx != nullptr, "the audio engine started (sceAudioOut)");
    if (!mx) return;
    static audio::Source sources[4];
    int played = 0;
    for (size_t i = 0; i < clips.size(); i++) {
        std::shared_ptr<const audio::ClipAudio> a = audio::clip_audio(clips[i]);
        if (!a) continue;
        sources[i].clip = a;
        mx->play(sources[i]);
        played++;
        RLOG("audio", "playing %s (%d Hz, %d channels, %.2f s)", clips[i]->name.c_str(), clips[i]->frequency,
             clips[i]->channels, clips[i]->length);
    }
    check(played > 0, "played " + std::to_string(played) + " of the data's clips through the mixer");
}

// The device's very first scene: a target cleared in it and destroyed before it completes. Its
// fence must be pending (scene 1 is the sentinel that is complete from the start, so real
// scenes start at 2), and its memory must not go back to the heap before the fence passes.
void probe_first_scene_fence(gfx::Device* dev) {
    gfx::TextureDesc d;
    d.width = d.height = 64;
    d.render_target = true;
    std::unique_ptr<gfx::Texture> rt = dev->create_texture(d);
    if (!rt) {
        check(false, "first-scene fence: no 64x64 target");
        return;
    }
    auto allocations = [] {
        gfx::gxm::MemoryStats m = gfx::gxm::memory_stats();
        return m.cdram.allocations + m.lpddr.allocations;
    };
    const size_t before = allocations();
    dev->set_render_target(rt.get(), nullptr);
    const float black[4] = {0, 0, 0, 1};
    dev->clear(true, black, false, 0, false, 0);
    const uint64_t fence = dev->insert_fence();
    const bool pending = !dev->fence_done(fence);
    dev->set_render_target(nullptr, nullptr);
    rt.reset();  // ends the scene; its memory is retired, not freed
    const size_t after = allocations();
    const bool freed = after < before;
    const bool done_when_freed = !freed || dev->fence_done(fence);
    check(fence >= 2 && pending && done_when_freed,
          "first scene's fence " + std::to_string(fence) + (pending ? " pending" : " already done") +
              " while it draws; its target's memory " + (freed ? "freed" : "kept") + " when destroyed before it finished");
}

bool read_bytes(const std::string& path, std::vector<uint8_t>& out) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    out.clear();
    uint8_t buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.insert(out.end(), buf, buf + n);
    std::fclose(f);
    return !out.empty();
}

bool write_bytes(const std::string& path, const uint8_t* data, size_t n) {
    // Removed first: Vita3K's open doesn't truncate an existing file.
    std::remove(path.c_str());
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    bool ok = std::fwrite(data, 1, n, f) == n;
    return std::fclose(f) == 0 && ok;
}

// The GXP cache against damaged entries: a truncated file and one with a flipped payload byte
// are each compiled again (not used), the GXP check refuses a truncated program and one whose
// parameter table points outside it, and the device refuses a truncated program.
void probe_shader_cache(gfx::Device* dev) {
    using gfx::gxm::CompileResult;
    const std::string src = "float4 main(uniform float4 tint) : COLOR { return tint * 0.5; }\n";
    const std::vector<std::string> defs = {"RADICAL_CACHE_PROBE"};
    const std::string path = gfx::gxm::cache_path(gfx::Stage::Fragment, src, defs);
    std::vector<std::string> bad;
    CompileResult r;
    if (!gfx::gxm::compile(gfx::Stage::Fragment, src, defs, r)) {
        check(false, "cache probe: the test program doesn't compile: " + r.log);
        return;
    }
    std::vector<uint8_t> file;
    if (!read_bytes(path, file) || file.size() < 64) {
        check(false, "cache probe: no cache entry at " + path);
        return;
    }
    // Truncated file.
    write_bytes(path, file.data(), file.size() / 2);
    CompileResult t;
    bool ok = gfx::gxm::compile(gfx::Stage::Fragment, src, defs, t);
    if (!ok || t.from_cache) bad.push_back("a truncated entry was not compiled again");
    // A flipped byte in the GXP (same size).
    if (read_bytes(path, file)) {
        file[file.size() - 9] ^= 0x5a;
        write_bytes(path, file.data(), file.size());
    }
    CompileResult c;
    ok = gfx::gxm::compile(gfx::Stage::Fragment, src, defs, c);
    if (!ok || c.from_cache) bad.push_back("a corrupt entry was not compiled again");
    CompileResult again;
    ok = gfx::gxm::compile(gfx::Stage::Fragment, src, defs, again);
    if (!ok || !again.from_cache) bad.push_back("the rewritten entry is not read from the cache");
    // The GXP layout check itself, and the device.
    std::string why;
    if (!gfx::gxm::validate_gxp(r.gxp.data(), r.gxp.size(), &why)) bad.push_back("a good GXP fails the check: " + why);
    if (gfx::gxm::validate_gxp(r.gxp.data(), r.gxp.size() / 2)) bad.push_back("a truncated GXP passes the check");
    std::vector<uint8_t> moved = r.gxp;
    const uint32_t far = 0x7fff0000u;
    std::memcpy(&moved[40], &far, 4);  // parameters_offset
    if (gfx::gxm::validate_gxp(moved.data(), moved.size())) bad.push_back("a GXP whose parameters lie outside it passes");
    if (dev->create_program(gfx::Stage::Fragment, r.gxp.data(), r.gxp.size() / 2)) bad.push_back("the device took a truncated GXP");
    if (!dev->create_program(gfx::Stage::Fragment, r.gxp.data(), r.gxp.size())) bad.push_back("the device refused the good GXP");
    std::string list;
    for (const std::string& b : bad) list += "; " + b;
    check(bad.empty(), "GXP cache: truncated and corrupt entries compiled again, bad GXP refused" + list);
}

// The names a Cg source tests with #ifdef, #ifndef and defined(): its keywords and its HAS_ constants. RADICAL_ names
// are the source's own switches (builtin_cg.cpp), never a variant's.
void cg_switches(const std::string& src, std::vector<std::string>& keywords, std::vector<std::string>& has) {
    auto ident = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; };
    for (const char* lead : {"#ifdef ", "#ifndef ", "defined("}) {
        const size_t n = std::strlen(lead);
        for (size_t at = src.find(lead); at != std::string::npos; at = src.find(lead, at + n)) {
            size_t b = at + n, e = b;
            while (e < src.size() && ident(src[e])) e++;
            const std::string name = src.substr(b, e - b);
            if (name.empty() || name.compare(0, 8, "RADICAL_") == 0) continue;
            std::vector<std::string>& list = name.compare(0, 4, "HAS_") == 0 ? has : keywords;
            if (std::find(list.begin(), list.end(), name) == list.end()) list.push_back(name);
        }
    }
}

// The built-in programs the default check compiles: one of each kind (blit, sprite, UI, text).
constexpr const char* kRepresentativeCg[] = {"Hidden/BlitCopy", "Sprites/Default", "UI/Default",
                                             "TextMeshPro/Distance Field"};

// Built-in Cg programs, both stages, compiled by the console's compiler. By default the representative few above, without
// keywords, each with none and with all of the HAS_ constants it reads. With the full sweep (kFullCgSweep) every program
// under: no keywords, each keyword alone, and all of them (UNDERLAY_ON and UNDERLAY_INNER, which exclude each other in
// Unity, in two sets), each with and without its HAS_ constants. Each result must pass the GXP check and register with
// the device.
void probe_builtin_cg(gfx::Device* dev) {
    int compiled = 0, programs = 0;
    double seconds = 0;
    std::vector<std::string> bad;
    for (const CgProgram& p : builtin_cg_programs()) {
        if (!kFullCgSweep &&
            std::none_of(std::begin(kRepresentativeCg), std::end(kRepresentativeCg), [&](const char* n) { return p.shader == n; }))
            continue;
        programs++;
        for (int stage = 0; stage < 2; stage++) {
            const std::string& src = stage == 0 ? p.vertex : p.fragment;
            const gfx::Stage st = stage == 0 ? gfx::Stage::Vertex : gfx::Stage::Fragment;
            std::vector<std::string> keywords, has;
            cg_switches(p.vertex + p.fragment, keywords, has);  // a keyword either stage reads is the variant's
            std::vector<std::string> stage_kw, stage_has;
            cg_switches(src, stage_kw, stage_has);
            std::vector<std::vector<std::string>> sets = {{}};
            if (kFullCgSweep) {
                for (const std::string& k : keywords) sets.push_back({k});
                std::vector<std::string> all_on, all_inner;
                for (const std::string& k : keywords) {
                    if (k != "UNDERLAY_INNER") all_on.push_back(k);
                    if (k != "UNDERLAY_ON") all_inner.push_back(k);
                }
                if (all_on.size() > 1) sets.push_back(all_on);
                if (all_inner.size() > 1 && all_inner != all_on) sets.push_back(all_inner);
            }
            for (const std::vector<std::string>& set : sets)
                for (int with_has = 0; with_has < 2; with_has++) {
                    std::vector<std::string> defines = set;
                    if (with_has) defines.insert(defines.end(), stage_has.begin(), stage_has.end());
                    gfx::gxm::CompileResult r;
                    std::string what = p.shader + (stage == 0 ? " vertex" : " fragment");
                    for (const std::string& d : set) what += " " + d;
                    what += with_has ? " (+HAS_)" : "";
                    if (!gfx::gxm::compile(st, src, defines, r)) {
                        bad.push_back(what + ": " + r.log);
                        continue;
                    }
                    std::string why;
                    if (!gfx::gxm::validate_gxp(r.gxp.data(), r.gxp.size(), &why)) {
                        bad.push_back(what + ": bad GXP: " + why);
                        continue;
                    }
                    if (!dev->create_program(st, r.gxp.data(), r.gxp.size())) {
                        bad.push_back(what + ": the device refused it");
                        continue;
                    }
                    compiled++;
                    seconds += r.seconds;
                    if (!r.log.empty()) RLOG("probe", "builtin-cg %s: compiler: %s", what.c_str(), r.log.c_str());
                }
        }
    }
    for (const std::string& b : bad) RERROR("probe", "builtin-cg %s", b.c_str());
    check(bad.empty() && compiled > 0, std::string("builtin-cg (") + (kFullCgSweep ? "full sweep" : "representative") +
                                           "): " + std::to_string(compiled) + " programs of " + std::to_string(programs) +
                                           " of the " + std::to_string(builtin_cg_programs().size()) +
                                           " built-in shaders compiled (" + std::to_string(int(seconds * 1000)) + " ms), " +
                                           std::to_string(bad.size()) + " failed");
}

// Optional A/B shader compiler parity probe: runs only when both `app0:parity-psp2.bin` and
// `app0:parity-vsc.bin` (RGXP packs built from the same Cg jobs by psp2cgc and vita-shaderc)
// are packaged in the probe VPK. Compares rendered RGBA8 pixels across major built-in &
// internal shaders (including D24S8/D32F depth/shadow sampling) and measures SGX543 ms/quad.
void probe_shader_parity(gfx::Device* dev) {
    auto read_pack = [](const char* path, std::vector<uint8_t>& bytes,
                        std::vector<gfx::gxm::CachePackEntry>& idx) -> bool {
        std::FILE* f = std::fopen(path, "rb");
        if (!f) return false;
        std::fseek(f, 0, SEEK_END);
        long sz = std::ftell(f);
        std::fseek(f, 0, SEEK_SET);
        if (sz <= 12 || sz > (16 << 20)) {
            std::fclose(f);
            return false;
        }
        bytes.resize(size_t(sz));
        const bool ok = std::fread(bytes.data(), 1, bytes.size(), f) == bytes.size();
        std::fclose(f);
        std::string why;
        return ok && gfx::gxm::parse_cache_pack_index(bytes.data(), bytes.size(), bytes.size(), idx, why);
    };
    std::vector<uint8_t> psp_bytes, vsc_bytes;
    std::vector<gfx::gxm::CachePackEntry> psp_idx, vsc_idx;
    if (!read_pack("app0:parity-psp2.bin", psp_bytes, psp_idx) ||
        !read_pack("app0:parity-vsc.bin", vsc_bytes, vsc_idx))
        return;

    RLOG("parity", "running psp2cgc (%u) vs vita-shaderc (%u) pixel & GPU fill parity probe",
         unsigned(psp_idx.size()), unsigned(vsc_idx.size()));

    auto load_prog = [&](const std::vector<uint8_t>& pack, const std::vector<gfx::gxm::CachePackEntry>& idx,
                         gfx::Stage stage, const std::string& src, const std::vector<std::string>& defs,
                         const gfx::ProgramLayout& layout) -> std::unique_ptr<gfx::Program> {
        const uint64_t key = gfx::gxm::cache_key(stage, src, defs);
        const auto* e = gfx::gxm::find_in_cache_pack(idx, key);
        if (!e) return nullptr;
        std::vector<uint8_t> entry(pack.begin() + ptrdiff_t(e->offset), pack.begin() + ptrdiff_t(e->offset + e->size));
        std::vector<uint8_t> gxp;
        std::string why;
        if (!gfx::gxm::unwrap_entry(entry, key, {}, false, gxp, why)) {
            RERROR("parity", "unwrap %016llx failed: %s", (unsigned long long)key, why.c_str());
            return nullptr;
        }
        return dev->create_program(stage, gxp.data(), gxp.size(), &layout);
    };

    constexpr int kS = 64;
    std::vector<uint8_t> tex_px(kS * kS * 4);
    for (int y = 0; y < kS; ++y) {
        for (int x = 0; x < kS; ++x) {
            const float fx = (x + 0.5f) / kS, fy = (y + 0.5f) / kS;
            const float dx = fx - 0.5f, dy = fy - 0.5f;
            const float dist = std::sqrt(dx * dx + dy * dy);
            const float sdf = std::clamp(0.85f - dist * 1.4f, 0.0f, 1.0f);
            size_t o = size_t(y * kS + x) * 4;
            tex_px[o + 0] = uint8_t(std::clamp(int(fx * 255.0f), 0, 255));
            tex_px[o + 1] = uint8_t(std::clamp(int(fy * 255.0f), 0, 255));
            tex_px[o + 2] = uint8_t(((x ^ y) & 31) * 8);
            tex_px[o + 3] = uint8_t(std::clamp(int(sdf * 255.0f), 0, 255));
        }
    }
    gfx::TextureDesc td{kS, kS, 1, gfx::Format::RGBA8, false};
    auto test_tex = dev->create_texture(td);
    dev->update_texture(test_tex.get(), 0, tex_px.data(), kS * 4);
    gfx::TextureDesc rtd{kS, kS, 1, gfx::Format::RGBA8, true};
    auto rt_a = dev->create_texture(rtd);
    auto rt_b = dev->create_texture(rtd);
    gfx::TextureDesc btd{960, 544, 1, gfx::Format::RGBA8, true};
    auto rt_bench = dev->create_texture(btd);
    gfx::TextureDesc bdsd{960, 544, 1, gfx::Format::D24S8, true};
    auto ds_bench = dev->create_texture(bdsd);
    gfx::TextureDesc pdsd{kS, kS, 1, gfx::Format::D24S8, true};
    auto parity_ds = dev->create_texture(pdsd);
    gfx::TextureDesc dtd{kS, kS, 1, gfx::Format::D24S8, true};
    dtd.sample_depth = true;
    auto gbuf_d = dev->create_texture(dtd);
    gfx::TextureDesc std_d{kS, kS, 1, gfx::Format::D32F, true};
    std_d.sample_depth = true;
    auto smap_d = dev->create_texture(std_d);
    auto norm_rt = dev->create_texture(rtd);

    struct PV { float px, py, pz, nx, ny, nz, r, g, b, a, u, v, tw, tg; };
    const PV quad_v[6] = {
        {-1, -1, 0.5f, 0, 0, -1, 1.0f, 0.8f, 0.6f, 0.9f, 0, 0, 0, 24.0f},
        { 1, -1, 0.5f, 0, 0, -1, 0.4f, 1.0f, 0.7f, 0.7f, 1, 0, 0, 24.0f},
        {-1,  1, 0.5f, 0, 0, -1, 0.7f, 0.5f, 1.0f, 1.0f, 0, 1, 0, 24.0f},
        { 1, -1, 0.5f, 0, 0, -1, 0.4f, 1.0f, 0.7f, 0.7f, 1, 0, 0, 24.0f},
        { 1,  1, 0.5f, 0, 0, -1, 0.9f, 0.9f, 0.3f, 0.5f, 1, 1, 0, 24.0f},
        {-1,  1, 0.5f, 0, 0, -1, 0.7f, 0.5f, 1.0f, 1.0f, 0, 1, 0, 24.0f},
    };
    auto quad_vb = dev->create_buffer(gfx::BufferKind::Vertex, sizeof quad_v, quad_v, gfx::BufferUsage::Static);
    const gfx::VertexAttrib quad_at[4] = {
        {gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 3, 0, 0},
        {gfx::Semantic::Normal,   0, gfx::AttribFormat::Float32, 3, 0, 12},
        {gfx::Semantic::Color,    0, gfx::AttribFormat::Float32, 4, 0, 24},
        {gfx::Semantic::TexCoord, 0, gfx::AttribFormat::Float32, 4, 0, 40},
    };

    // Prepare real D24S8 depth + D32F shadow map + normals RT for LegacyPrepass parity.
    {
        const float nrm[4] = {0.5f, 1.0f, 0.5f, 0.5f};
        const float z0[4] = {0, 0, 0, 0};
        const CgProgram* uc = find_cg_program("Unlit/Color", 0, {});
        gfx::ProgramLayout dlay;
        dlay.constants = {{"unity_ObjectToWorld", 0, 0, 64}, {"unity_MatrixVP", 0, 64, 64}};
        gfx::ProgramLayout empty_lay{};
        auto d_vs = uc ? load_prog(psp_bytes, psp_idx, gfx::Stage::Vertex, uc->vertex, {}, dlay) : nullptr;
        auto d_fs = uc ? load_prog(psp_bytes, psp_idx, gfx::Stage::Fragment, uc->fragment, {}, empty_lay) : nullptr;
        if (d_vs && d_fs) {
            Matrix4 id = Matrix4::identity();
            struct { Matrix4 o2w, vp; } dcb{id, id};
            dev->retain_depth(gbuf_d.get());
            dev->retain_depth(smap_d.get());
            dev->set_render_target(norm_rt.get(), gbuf_d.get());
            dev->set_viewport({0, 0, kS, kS});
            dev->clear(true, nrm, true, 0.0f, false, 0);
            dev->set_constants(gfx::Stage::Vertex, 0, &dcb, sizeof dcb);
            gfx::DrawCall dc;
            dc.vs = d_vs.get();
            dc.ps = d_fs.get();
            dc.state.ztest = 7;
            dc.state.zwrite = true;
            dc.state.cull = 0;
            dc.state.blend.write_mask = 0;
            dc.attribs = quad_at;
            dc.attrib_count = 1;
            dc.stream_count = 1;
            dc.streams[0] = {quad_vb.get(), sizeof(PV), 0};
            dc.index_count = 6;
            dev->draw(dc);
            const float svs[12 * 3] = {
                -1, -1, 0.75f, 0, -1, 0.75f, -1, 1, 0.75f, 0, -1, 0.75f, 0, 1, 0.75f, -1, 1, 0.75f,
                 0, -1, 0.25f, 1, -1, 0.25f,  0, 1, 0.25f, 1, -1, 0.25f, 1, 1, 0.25f,  0, 1, 0.25f,
            };
            auto svb = dev->create_buffer(gfx::BufferKind::Vertex, sizeof svs, svs, gfx::BufferUsage::Static);
            dev->set_render_target(nullptr, smap_d.get());
            dev->set_viewport({0, 0, kS, kS});
            dev->clear(false, z0, true, 0.0f, false, 0);
            dev->set_constants(gfx::Stage::Vertex, 0, &dcb, sizeof dcb);
            dc.streams[0] = {svb.get(), 12, 0};
            dc.index_count = 12;
            dev->draw(dc);
        }
    }
    gfx::Texture* dsnap = dev->snapshot_depth(gbuf_d.get());
    gfx::Texture* ssnap = dev->snapshot_depth(smap_d.get());

    auto measure_scene_ms = [&](gfx::Program* vs, gfx::Program* ps, const void* vcb, size_t vsz,
                                const void* fcb, size_t fsz, bool prepass_tex, int nquads) -> double {
        const float z0[4] = {0.1f, 0.2f, 0.3f, 1.0f};
        const gfx::Sampler smp{gfx::Filter::Bilinear, gfx::Wrap::Clamp, gfx::Wrap::Clamp};
        const gfx::Sampler pt{gfx::Filter::Point, gfx::Wrap::Clamp, gfx::Wrap::Clamp};
        double times[5];
        for (int rep = 0; rep < 5; ++rep) {
            gfx::gxm::finish_for_tests();
            const double t0 = platform::now();
            dev->set_render_target(rt_bench.get(), ds_bench.get());
            dev->set_viewport({0, 0, 960, 544});
            dev->clear(true, z0, true, 0.0f, false, 0);
            if (nquads > 0 && vs && ps) {
                if (vcb && vsz) dev->set_constants(gfx::Stage::Vertex, 0, vcb, vsz);
                if (fcb && fsz) dev->set_constants(gfx::Stage::Fragment, 0, fcb, fsz);
                if (prepass_tex) {
                    dev->set_texture_and_sampler(gfx::Stage::Fragment, 0, norm_rt.get(), 0, pt);
                    dev->set_texture_and_sampler(gfx::Stage::Fragment, 1, dsnap, 1, pt);
                    dev->set_texture_and_sampler(gfx::Stage::Fragment, 2, ssnap, 2, pt);
                    dev->set_texture_and_sampler(gfx::Stage::Fragment, 3, ssnap, 3, pt);
                    dev->set_texture_and_sampler(gfx::Stage::Fragment, 4, ssnap, 4, pt);
                } else {
                    dev->set_texture_and_sampler(gfx::Stage::Fragment, 0, test_tex.get(), 0, smp);
                    dev->set_texture_and_sampler(gfx::Stage::Fragment, 1, test_tex.get(), 1, smp);
                }
                gfx::DrawCall dc;
                dc.vs = vs;
                dc.ps = ps;
                dc.state.ztest = 8;
                dc.state.zwrite = false;
                dc.state.cull = 0;
                if (!prepass_tex) {
                    dc.state.blend.src = 1;
                    dc.state.blend.dst = 10;
                    dc.state.blend.src_alpha = 1;
                    dc.state.blend.dst_alpha = 10;
                }
                dc.attribs = quad_at;
                dc.attrib_count = 4;
                dc.stream_count = 1;
                dc.streams[0] = {quad_vb.get(), sizeof(PV), 0};
                dc.index_count = 6;
                for (int q = 0; q < nquads; ++q) dev->draw(dc);
            }
            gfx::gxm::finish_for_tests();
            times[rep] = (platform::now() - t0) * 1000.0;
        }
        std::sort(times, times + 5);
        return times[2];
    };
    const double base_scene_ms = measure_scene_ms(nullptr, nullptr, nullptr, 0, nullptr, 0, false, 0);

    auto run_pair = [&](const char* label, const std::string& vs_src, const std::vector<std::string>& vdefs,
                        const gfx::ProgramLayout& vlay, const void* vcb, size_t vsz,
                        const std::string& fs_src, const std::vector<std::string>& fdefs,
                        const gfx::ProgramLayout& flay, const void* fcb, size_t fsz,
                        bool prepass_tex, int max_tol, bool do_bench, bool alpha_blend = false, bool zwrite = false) {
        auto vs_p = load_prog(psp_bytes, psp_idx, gfx::Stage::Vertex, vs_src, vdefs, vlay);
        auto fs_p = load_prog(psp_bytes, psp_idx, gfx::Stage::Fragment, fs_src, fdefs, flay);
        auto vs_v = load_prog(vsc_bytes, vsc_idx, gfx::Stage::Vertex, vs_src, vdefs, vlay);
        auto fs_v = load_prog(vsc_bytes, vsc_idx, gfx::Stage::Fragment, fs_src, fdefs, flay);
        if (!vs_p || !fs_p || !vs_v || !fs_v) {
            check(false, std::string("parity ") + label + ": missing program");
            return;
        }
        auto draw_to = [&](gfx::Texture* rt, gfx::Program* vs, gfx::Program* ps, std::vector<uint8_t>& out) {
            const float bg[4] = {0.125f, 0.25f, 0.375f, 1.0f};
            const gfx::Sampler smp{gfx::Filter::Bilinear, gfx::Wrap::Clamp, gfx::Wrap::Clamp};
            const gfx::Sampler pt{gfx::Filter::Point, gfx::Wrap::Clamp, gfx::Wrap::Clamp};
            dev->set_render_target(rt, parity_ds.get());
            dev->set_viewport({0, 0, kS, kS});
            dev->clear(true, bg, true, 0.0f, false, 0);
            if (vcb && vsz) dev->set_constants(gfx::Stage::Vertex, 0, vcb, vsz);
            if (fcb && fsz) dev->set_constants(gfx::Stage::Fragment, 0, fcb, fsz);
            if (prepass_tex) {
                dev->set_texture_and_sampler(gfx::Stage::Fragment, 0, norm_rt.get(), 0, pt);
                dev->set_texture_and_sampler(gfx::Stage::Fragment, 1, dsnap, 1, pt);
                dev->set_texture_and_sampler(gfx::Stage::Fragment, 2, ssnap, 2, pt);
                dev->set_texture_and_sampler(gfx::Stage::Fragment, 3, ssnap, 3, pt);
                dev->set_texture_and_sampler(gfx::Stage::Fragment, 4, ssnap, 4, pt);
            } else {
                dev->set_texture_and_sampler(gfx::Stage::Fragment, 0, test_tex.get(), 0, smp);
                dev->set_texture_and_sampler(gfx::Stage::Fragment, 1, test_tex.get(), 1, smp);
            }
            gfx::DrawCall dc;
            dc.vs = vs;
            dc.ps = ps;
            dc.state.ztest = zwrite ? 7 : 8;
            dc.state.zwrite = zwrite;
            dc.state.cull = 0;
            if (alpha_blend) {
                dc.state.blend.src = 1;
                dc.state.blend.dst = 10;
                dc.state.blend.src_alpha = 1;
                dc.state.blend.dst_alpha = 10;
            }
            dc.attribs = quad_at;
            dc.attrib_count = 4;
            dc.stream_count = 1;
            dc.streams[0] = {quad_vb.get(), sizeof(PV), 0};
            dc.index_count = 6;
            dev->draw(dc);
            dev->read_pixels(rt, 0, 0, kS, kS, out);
        };
        std::vector<uint8_t> px_p, px_v;
        draw_to(rt_a.get(), vs_p.get(), fs_p.get(), px_p);
        draw_to(rt_b.get(), vs_v.get(), fs_v.get(), px_v);
        int max_d = 0, ch_max[4] = {}, exact = 0, within1 = 0, nonbg = 0;
        const int total = kS * kS;
        if (px_p.size() == size_t(total) * 4 && px_v.size() == size_t(total) * 4) {
            for (int i = 0; i < total; ++i) {
                int pd = 0;
                for (int c = 0; c < 4; ++c) {
                    int d = std::abs(int(px_p[size_t(i) * 4 + c]) - int(px_v[size_t(i) * 4 + c]));
                    if (d > pd) pd = d;
                    if (d > ch_max[c]) ch_max[c] = d;
                }
                if (pd > max_d) max_d = pd;
                if (pd == 0) ++exact;
                if (pd <= 1) ++within1;
                if (px_p[size_t(i) * 4 + 0] != 32 || px_p[size_t(i) * 4 + 1] != 64 || px_p[size_t(i) * 4 + 2] != 96)
                    ++nonbg;
            }
        } else {
            max_d = 255;
        }
        double ms_p = 0.0, ms_v = 0.0;
        if (do_bench) {
            constexpr int kQ = 6;
            ms_p = (measure_scene_ms(vs_p.get(), fs_p.get(), vcb, vsz, fcb, fsz, prepass_tex, kQ) - base_scene_ms) / kQ;
            ms_v = (measure_scene_ms(vs_v.get(), fs_v.get(), vcb, vsz, fcb, fsz, prepass_tex, kQ) - base_scene_ms) / kQ;
        }
        const int ci = (kS / 2 * kS + kS / 2) * 4;
        const int c0 = 0;
        RLOG("parity", "%-26s max=%2d(rgba=%d,%d,%d,%d) exact=%5.1f%% <=1=%5.1f%% drawn=%4d/%d ctr=(%u,%u,%u,%u)/(%u,%u,%u,%u) c0=(%u,%u,%u,%u) | psp2=%.3fms vsc=%.3fms",
             label, max_d, ch_max[0], ch_max[1], ch_max[2], ch_max[3],
             100.0 * exact / total, 100.0 * within1 / total, nonbg, total,
             px_p.size() > size_t(ci + 3) ? px_p[ci] : 0u, px_p.size() > size_t(ci + 3) ? px_p[ci + 1] : 0u,
             px_p.size() > size_t(ci + 3) ? px_p[ci + 2] : 0u, px_p.size() > size_t(ci + 3) ? px_p[ci + 3] : 0u,
             px_v.size() > size_t(ci + 3) ? px_v[ci] : 0u, px_v.size() > size_t(ci + 3) ? px_v[ci + 1] : 0u,
             px_v.size() > size_t(ci + 3) ? px_v[ci + 2] : 0u, px_v.size() > size_t(ci + 3) ? px_v[ci + 3] : 0u,
             px_p.size() > size_t(c0 + 3) ? px_p[c0] : 0u, px_p.size() > size_t(c0 + 3) ? px_p[c0 + 1] : 0u,
             px_p.size() > size_t(c0 + 3) ? px_p[c0 + 2] : 0u, px_p.size() > size_t(c0 + 3) ? px_p[c0 + 3] : 0u,
             ms_p, ms_v);
        check(max_d <= max_tol && nonbg > 0, std::string("parity ") + label + " (max_diff=" + std::to_string(max_d) + ")");
    };

    const Matrix4 id = Matrix4::identity();
    if (const CgProgram* p = find_cg_program("Hidden/BlitCopy", 0, {})) {
        struct { Matrix4 o2w, vp; Vector4 col; } cb{id, id, {0.8f, 0.9f, 1.0f, 1.0f}};
        gfx::ProgramLayout vl{{{"unity_ObjectToWorld", 0, 0, 64}, {"unity_MatrixVP", 0, 64, 64}}, {}};
        gfx::ProgramLayout fl{{{"_Color", 0, 128, 16}}, {{"_MainTex", 0, 0}}};
        run_pair("Hidden/BlitCopy", p->vertex, {}, vl, &cb, sizeof cb, p->fragment, {"HAS__Color"}, fl, &cb, sizeof cb, false, 1, false);
    }
    if (const CgProgram* p = find_cg_program("Sprites/Default", 0, {})) {
        struct { Matrix4 o2w, vp; Vector4 col, rcol, flip; } cb{id, id, {0.9f, 0.8f, 1.0f, 0.95f}, {1, 1, 0.85f, 1}, {1, 1, 0, 0}};
        gfx::ProgramLayout vl{{{"unity_ObjectToWorld", 0, 0, 64}, {"unity_MatrixVP", 0, 64, 64},
                               {"_Color", 0, 128, 16}, {"_RendererColor", 0, 144, 16}, {"_Flip", 0, 160, 8}}, {}};
        gfx::ProgramLayout fl{{}, {{"_MainTex", 0, 0}}};
        run_pair("Sprites/Default", p->vertex, {"HAS__Color", "HAS__RendererColor", "HAS__Flip"}, vl, &cb, sizeof cb,
                 p->fragment, {}, fl, nullptr, 0, false, 2, true);
    }
    if (const CgProgram* p = find_cg_program("Sprites/Mask", 0, {})) {
        struct { Matrix4 o2w, vp; Vector4 col, cut; } cb{id, id, {0.2f, 0.8f, 0.4f, 1.0f}, {0.5f, 0, 0, 0}};
        gfx::ProgramLayout vl{{{"unity_ObjectToWorld", 0, 0, 64}, {"unity_MatrixVP", 0, 64, 64}}, {}};
        gfx::ProgramLayout fl{{{"_Color", 0, 128, 16}, {"_Cutoff", 0, 144, 4}}, {{"_MainTex", 0, 0}}};
        run_pair("Sprites/Mask", p->vertex, {}, vl, &cb, sizeof cb, p->fragment, {"HAS__Color", "HAS__Cutoff"}, fl, &cb, sizeof cb, false, 2, true, false, true);
    }
    if (const CgProgram* p = find_cg_program("UI/Default", 0, {})) {
        struct { Matrix4 o2w, vp, proj; Vector4 scr, col, clip, add; } cb{
            id, id, id, {64, 64, 0, 0}, {0.9f, 0.95f, 0.85f, 1.0f}, {-0.7f, -0.7f, 0.7f, 0.7f}, {0.05f, 0.02f, 0.0f, 0.0f}};
        gfx::ProgramLayout vl{{{"unity_ObjectToWorld", 0, 0, 64}, {"unity_MatrixVP", 0, 64, 64},
                               {"glstate_matrix_projection", 0, 128, 64}, {"_ScreenParams", 0, 192, 16},
                               {"_Color", 0, 208, 16}, {"_ClipRect", 0, 224, 16}}, {}};
        gfx::ProgramLayout fl{{{"_ClipRect", 0, 224, 16}, {"_TextureSampleAdd", 0, 240, 16}}, {{"_MainTex", 0, 0}}};
        run_pair("UI/Default (CLIP+ALPHA)", p->vertex,
                 {"UNITY_UI_CLIP_RECT", "UNITY_UI_ALPHACLIP", "HAS_glstate_matrix_projection", "HAS__ScreenParams", "HAS__Color", "HAS__ClipRect"},
                 vl, &cb, sizeof cb, p->fragment,
                 {"UNITY_UI_CLIP_RECT", "UNITY_UI_ALPHACLIP", "HAS__ClipRect", "HAS__TextureSampleAdd"},
                 fl, &cb, sizeof cb, false, 2, true, true, false);
    }
    if (const CgProgram* p = find_cg_program("TextMeshPro/Mobile/Distance Field", 0, {})) {
        struct { Matrix4 o2w, vp, proj; Vector4 scr, face, outc, underc; float outw, outs, udil, usoft, uox, uoy; } cb{
            id, id, id, {64, 64, 0, 0}, {1, 0.9f, 0.8f, 1}, {0.1f, 0.2f, 0.9f, 1}, {0.05f, 0.05f, 0.05f, 0.8f},
            0.15f, 0.05f, 0.1f, 0.15f, 0.4f, -0.4f};
        gfx::ProgramLayout vl{{{"unity_ObjectToWorld", 0, 0, 64}, {"unity_MatrixVP", 0, 64, 64},
                               {"glstate_matrix_projection", 0, 128, 64}, {"_ScreenParams", 0, 192, 16},
                               {"_UnderlayOffsetX", 0, 272, 4}, {"_UnderlayOffsetY", 0, 276, 4}}, {}};
        gfx::ProgramLayout fl{{{"_FaceColor", 0, 208, 16}, {"_OutlineColor", 0, 224, 16}, {"_UnderlayColor", 0, 240, 16},
                               {"_OutlineWidth", 0, 256, 4}, {"_OutlineSoftness", 0, 260, 4},
                               {"_UnderlayDilate", 0, 264, 4}, {"_UnderlaySoftness", 0, 268, 4}}, {{"_MainTex", 0, 0}}};
        run_pair("TMP Mobile SDF (OUT+UND)", p->vertex,
                 {"OUTLINE_ON", "UNDERLAY_ON", "HAS_glstate_matrix_projection", "HAS__ScreenParams", "HAS__UnderlayOffsetX", "HAS__UnderlayOffsetY"},
                 vl, &cb, sizeof cb, p->fragment,
                 {"OUTLINE_ON", "UNDERLAY_ON", "HAS__FaceColor", "HAS__OutlineColor", "HAS__UnderlayColor",
                  "HAS__OutlineWidth", "HAS__OutlineSoftness", "HAS__UnderlayDilate", "HAS__UnderlaySoftness"},
                 fl, &cb, sizeof cb, false, 3, true);
    }
    if (const CgProgram* p = find_cg_program("Sprites/Diffuse", 1, {})) {
        struct { Matrix4 o2w, vp, w2l; Vector4 lpos, lcol; } cb{
            id, id, id, {0.2f, 0.1f, -0.5f, 1.0f}, {1.0f, 0.85f, 0.6f, 1.0f}};
        gfx::ProgramLayout vl{{{"unity_ObjectToWorld", 0, 0, 64}, {"unity_MatrixVP", 0, 64, 64},
                               {"unity_WorldToLight", 0, 128, 64}, {"_WorldSpaceLightPos0", 0, 192, 16}}, {}};
        gfx::ProgramLayout fl{{{"_LightColor0", 0, 208, 16}}, {{"_MainTex", 0, 0}}};
        run_pair("Sprites/Diffuse Add SPOT", p->vertex, {"SPOT"}, vl, &cb, sizeof cb,
                 p->fragment, {"SPOT", "HAS__LightColor0"}, fl, &cb, sizeof cb, false, 3, true);
    }
    if (const CgProgram* p = find_cg_program("Hidden/PostProcessing/Uber", 0, {})) {
        struct { Vector4 scr, vcol, vset; float vcen[2]; } cb{
            {64, 64, 0, 0}, {0.1f, 0.05f, 0.2f, 1.0f}, {1.8f, 2.0f, 1.5f, 1.0f}, {0.5f, 0.5f}};
        gfx::ProgramLayout vl{{}, {}};
        gfx::ProgramLayout fl{{{"_ScreenParams", 0, 0, 16}, {"_Vignette_Color", 0, 16, 16},
                               {"_Vignette_Settings", 0, 32, 16}, {"_Vignette_Center", 0, 48, 8}},
                              {{"_MainTex", 0, 0}, {"_Vignette_Mask", 1, 1}}};
        run_pair("PostProcess/Uber VIGNETTE", p->vertex, {}, vl, nullptr, 0, p->fragment,
                 {"VIGNETTE", "HAS__ScreenParams", "HAS__Vignette_Color", "HAS__Vignette_Settings", "HAS__Vignette_Center"},
                 fl, &cb, sizeof cb, false, 3, true);
    }
    {
        struct PreCB {
            Matrix4 clip_to_world, cascade_w2c[4];
            Vector4 cascade_bias[4], cascade_split[4];
            Matrix4 spot_w2c;
            Vector4 spot_bias, point_shadow, cascade_fade, shadow_meta, inv_map_sizes, inv_target_and_point;
            Vector4 eye, viewport, luminance, pass_meta, light_source, light_color, light_cone;
        } cb{};
        cb.clip_to_world = id;
        cb.cascade_w2c[0] = id;
        cb.cascade_bias[0] = {0, 0, float(kS), 0};
        cb.shadow_meta = {1, 0, 0, 0};
        cb.inv_map_sizes = {1.0f / kS, 1.0f / kS, 1.0f / kS, 1.0f / kS};
        cb.inv_target_and_point = {1.0f / kS, 1.0f / kS, 1.0f / kS, 1.0f / kS};
        cb.eye = {0, 10, 0, 0.1f};
        cb.viewport = {0, 0, float(kS), float(kS)};
        cb.luminance = {0.22f, 0.707f, 0.071f, 0};
        cb.pass_meta = {1, 1, 0, 1};
        cb.light_source = {0, 1, 0, 0};
        cb.light_color = {1, 0.9f, 0.8f, 0.5f};
        gfx::ProgramLayout vl{};
        gfx::ProgramLayout fl{};
        auto add = [&](const char* nm, size_t off, size_t sz) { fl.constants.push_back({nm, 0, int(off), int(sz)}); };
        add("clipToWorld", offsetof(PreCB, clip_to_world), sizeof(PreCB::clip_to_world));
        add("cascadeW2C", offsetof(PreCB, cascade_w2c), sizeof(PreCB::cascade_w2c));
        add("cascadeBias", offsetof(PreCB, cascade_bias), sizeof(PreCB::cascade_bias));
        add("cascadeSplit", offsetof(PreCB, cascade_split), sizeof(PreCB::cascade_split));
        add("spotW2C", offsetof(PreCB, spot_w2c), sizeof(PreCB::spot_w2c));
        add("spotBias", offsetof(PreCB, spot_bias), sizeof(PreCB::spot_bias));
        add("pointShadow", offsetof(PreCB, point_shadow), sizeof(PreCB::point_shadow));
        add("cascadeFade", offsetof(PreCB, cascade_fade), sizeof(PreCB::cascade_fade));
        add("shadowMeta", offsetof(PreCB, shadow_meta), sizeof(PreCB::shadow_meta));
        add("invMapSizes", offsetof(PreCB, inv_map_sizes), sizeof(PreCB::inv_map_sizes));
        add("invTargetAndPoint", offsetof(PreCB, inv_target_and_point), sizeof(PreCB::inv_target_and_point));
        add("eye", offsetof(PreCB, eye), sizeof(PreCB::eye));
        add("viewport", offsetof(PreCB, viewport), sizeof(PreCB::viewport));
        add("luminance", offsetof(PreCB, luminance), sizeof(PreCB::luminance));
        add("passMeta", offsetof(PreCB, pass_meta), sizeof(PreCB::pass_meta));
        add("lightSource", offsetof(PreCB, light_source), sizeof(PreCB::light_source));
        add("lightColor", offsetof(PreCB, light_color), sizeof(PreCB::light_color));
        add("lightCone", offsetof(PreCB, light_cone), sizeof(PreCB::light_cone));
        fl.textures = {{"normals", 0, 0}, {"depths", 1, 1}, {"shadowMap", 2, 2}, {"spotMap", 3, 3}, {"pointMap", 4, 4}};
        // LegacyPrepass RGB (D24S8 depth + D32F shadow + diffuse) is bit-exact; A (pow(nh, 64.25))
        // differs by up to 6 because vita-shaderc evaluates hv in F32 (matching IEEE-754 ~226.5)
        // while psp2cgc evaluates Cg half3 hv in FP16 (~231).
        run_pair("LegacyPrepass Unshadowed", gfx::gxm::kLegacyPrepassVertexCg, {}, vl, nullptr, 0,
                 gfx::gxm::kLegacyPrepassUnshadowedFragmentCg, {}, fl, &cb, sizeof cb, true, 6, true);
        run_pair("LegacyPrepass Shadowed", gfx::gxm::kLegacyPrepassVertexCg, {}, vl, nullptr, 0,
                 gfx::gxm::kLegacyPrepassFragmentCg, {}, fl, &cb, sizeof cb, true, 6, true);
    }
}

// The game's Cg programs, if the VPK carries them (tools/vita-engine/build.sh --cg).
void load_game_cg() {
    SceIoStat st;
    if (sceIoGetstat(kCgPrograms, &st) < 0) {
        RLOG("probe", "no %s: only the built-in Cg programs (a game's own shaders draw nothing)", kCgPrograms);
        return;
    }
    std::string why;
    const bool loaded = load_cg_programs(kCgPrograms, why);
    check(loaded, std::string("the port's Cg programs from ") + kCgPrograms + (why.empty() ? "" : ": " + why));
}

// A 32-bit line strip whose indices are 65536 and 65537: a horizontal line through the middle
// of a 64x64 target. Cut to 16 bits they would be 0 and 1, a vertical line.
void probe_line_strip32(gfx::Device* dev) {
    const char* vs_src = "void main(float2 position : POSITION, out float4 o : POSITION) { o = float4(position, 0.5, 1.0); }\n";
    const char* fs_src = "float4 main() : COLOR { return float4(1.0, 1.0, 1.0, 1.0); }\n";
    gfx::gxm::CompileResult v, f;
    if (!gfx::gxm::compile(gfx::Stage::Vertex, vs_src, {}, v) || !gfx::gxm::compile(gfx::Stage::Fragment, fs_src, {}, f)) {
        check(false, "line strip probe: programs don't compile: " + v.log + f.log);
        return;
    }
    auto vs = dev->create_program(gfx::Stage::Vertex, v.gxp.data(), v.gxp.size());
    auto ps = dev->create_program(gfx::Stage::Fragment, f.gxp.data(), f.gxp.size());
    const size_t n = 65538;
    std::vector<float> xy(n * 2, 0.0f);
    xy[0] = 0, xy[1] = -0.9f, xy[2] = 0, xy[3] = 0.9f;                         // 0, 1: vertical
    xy[65536 * 2] = -0.9f, xy[65536 * 2 + 1] = 0, xy[65537 * 2] = 0.9f, xy[65537 * 2 + 1] = 0;  // horizontal
    const uint32_t idx[2] = {65536, 65537};
    auto vb = dev->create_buffer(gfx::BufferKind::Vertex, xy.size() * 4, xy.data(), gfx::BufferUsage::Static);
    auto ib = dev->create_buffer(gfx::BufferKind::Index, sizeof idx, idx, gfx::BufferUsage::Static);
    gfx::TextureDesc d;
    d.width = d.height = 64;
    d.render_target = true;
    auto rt = dev->create_texture(d);
    if (!vs || !ps || !vb || !ib || !rt) {
        check(false, "line strip probe: no programs, buffers or target");
        return;
    }
    dev->set_render_target(rt.get(), nullptr);
    const float black[4] = {0, 0, 0, 1};
    dev->clear(true, black, false, 0, false, 0);
    gfx::DrawCall c;
    c.vs = vs.get();
    c.ps = ps.get();
    c.state.ztest = 0;
    c.state.zwrite = false;
    c.state.cull = 0;
    gfx::VertexAttrib a;
    a.semantic = gfx::Semantic::Position;
    a.format = gfx::AttribFormat::Float32;
    a.dim = 2;
    c.attribs = &a;
    c.attrib_count = 1;
    c.streams[0] = {vb.get(), 8, 0};
    c.stream_count = 1;
    c.index_buffer = ib.get();
    c.index32 = true;
    c.topology = gfx::Topology::LineStrip;
    c.index_count = 2;
    dev->draw(c);
    std::vector<uint8_t> px;
    const bool read = dev->read_pixels(rt.get(), 0, 0, 64, 64, px);
    dev->set_render_target(nullptr, nullptr);
    int across = 0, down = 0;  // lit pixels on the middle rows, and on the middle column away from them
    if (read)
        for (int y = 0; y < 64; y++)
            for (int x = 0; x < 64; x++) {
                bool lit = px[(size_t(y) * 64 + x) * 4] > 128;
                if (lit && (y == 31 || y == 32)) across++;
                if (lit && (x == 31 || x == 32) && (y < 28 || y > 35)) down++;
            }
    check(read && across >= 40 && down == 0, "32-bit line strip (indices 65536, 65537): " + std::to_string(across) +
                                                 " pixels lit across the middle, " + std::to_string(down) + " down it");
}

// Stencil (gfx::StencilState) on a 64x64 colour target with a D24S8 depth target, read back after each step, each
// quadrant checked at its centre: UnityEngine.UI.Mask's push, child and pop passes nested two deep (Replace under
// Always and under Equal with read and write masks, Zero), a stencil-only clear in the middle of the scene, IncrWrap
// and Invert, two-sided state and culling (which GXM state and cull mode reach D3D's front face, on the target and
// the back buffer, with and without front_ccw), and a colour target with no depth target, where stencil state changes
// nothing (D3D11 with no stencil view).
void probe_stencil(gfx::Device* dev) {
    const char* vs_src =
        "void main(float3 position : POSITION, float4 color : COLOR, out float4 o : POSITION, out float4 c : COLOR) {\n"
        "    o = float4(position, 1.0);\n    c = color;\n}\n";
    const char* fs_src = "float4 main(float4 c : COLOR) : COLOR { return c; }\n";
    gfx::gxm::CompileResult v, f;
    if (!gfx::gxm::compile(gfx::Stage::Vertex, vs_src, {}, v) || !gfx::gxm::compile(gfx::Stage::Fragment, fs_src, {}, f)) {
        check(false, "stencil probe: programs don't compile: " + v.log + f.log);
        return;
    }
    auto vs = dev->create_program(gfx::Stage::Vertex, v.gxp.data(), v.gxp.size());
    auto ps = dev->create_program(gfx::Stage::Fragment, f.gxp.data(), f.gxp.size());
    gfx::TextureDesc cd;
    cd.width = cd.height = 64;
    cd.render_target = true;
    gfx::TextureDesc dd = cd;
    dd.format = gfx::Format::D24S8;
    auto rt = dev->create_texture(cd);
    auto ds = dev->create_texture(dd);
    auto bare = dev->create_texture(cd);  // a colour target with no depth target
    if (!vs || !ps || !rt || !ds || !bare) {
        check(false, "stencil probe: no programs or targets");
        return;
    }
    struct Vertex {
        float x, y, z;
        uint8_t r, g, b, a;
    };
    std::vector<std::unique_ptr<gfx::Buffer>> keep;  // every draw's vertices live until the probe's end
    // Triangles in clip space (y up) at depth z, all of one colour, under `st`.
    auto draw = [&](const std::vector<float>& xy, const uint8_t* rgba, const gfx::PipelineState& st, float z = 0.5f) {
        std::vector<Vertex> vx;
        for (size_t i = 0; i + 1 < xy.size(); i += 2)
            vx.push_back({xy[i], xy[i + 1], z, rgba[0], rgba[1], rgba[2], rgba[3]});
        keep.push_back(dev->create_buffer(gfx::BufferKind::Vertex, vx.size() * sizeof(Vertex), vx.data(),
                                          gfx::BufferUsage::Static));
        gfx::DrawCall c;
        c.vs = vs.get();
        c.ps = ps.get();
        c.state = st;
        gfx::VertexAttrib a[2];
        a[0].semantic = gfx::Semantic::Position;
        a[0].format = gfx::AttribFormat::Float32;
        a[0].dim = 3;
        a[1].semantic = gfx::Semantic::Color;
        a[1].format = gfx::AttribFormat::UNorm8;
        a[1].dim = 4;
        a[1].offset = 12;
        c.attribs = a;
        c.attrib_count = 2;
        c.streams[0] = {keep.back().get(), uint32_t(sizeof(Vertex)), 0};
        c.stream_count = 1;
        c.index_count = uint32_t(vx.size());
        dev->draw(c);
    };
    auto draw_quad = [&](float x0, float y0, float x1, float y1, const uint8_t* rgba, const gfx::PipelineState& st,
                         float z = 0.5f) {
        draw({x0, y0, x1, y0, x0, y1, x1, y0, x1, y1, x0, y1}, rgba, st, z);
    };
    // The pass state: no depth test, no cull, colour written unless `color` is false, and the stencil given.
    auto state = [](uint8_t comp, uint8_t pass, uint8_t ref, uint8_t read, uint8_t write, bool color = true) {
        gfx::PipelineState st;
        st.ztest = 0;
        st.zwrite = false;
        st.cull = 0;
        st.blend.write_mask = color ? 15 : 0;
        st.stencil.enabled = true;
        st.stencil.ref = ref;
        st.stencil.read_mask = read;
        st.stencil.write_mask = write;
        st.stencil.front.comp = st.stencil.back.comp = comp;
        st.stencil.front.pass = st.stencil.back.pass = pass;
        return st;
    };
    enum : uint8_t { Never = 1, Equal = 3, NotEqual = 6, Always = 8 };
    enum : uint8_t { Keep = 0, Zero = 1, Replace = 2, Invert = 5, IncrWrap = 6 };
    const uint8_t red[4] = {255, 0, 0, 255}, green[4] = {0, 255, 0, 255}, blue[4] = {0, 0, 255, 255},
                  white[4] = {255, 255, 255, 255}, black[4] = {0, 0, 0, 255}, yellow[4] = {255, 255, 0, 255},
                  cyan[4] = {0, 255, 255, 255}, magenta[4] = {255, 0, 255, 255}, grey[4] = {128, 128, 128, 255};
    std::vector<std::string> bad;
    // Each quadrant's centre: top-left, top-right, bottom-left, bottom-right (rows top first).
    // A null target is the back buffer (960x544).
    auto expect = [&](gfx::Texture* t, const std::string& step, std::initializer_list<const uint8_t*> want) {
        const int w = t ? 64 : 960, h = t ? 64 : 544;
        std::vector<uint8_t> px;
        if (!dev->read_pixels(t, 0, 0, w, h, px)) {
            bad.push_back(step + ": no read-back");
            return;
        }
        const int at[4][2] = {{w / 4, h / 4}, {w * 3 / 4, h / 4}, {w / 4, h * 3 / 4}, {w * 3 / 4, h * 3 / 4}};
        const char* names[4] = {"top-left", "top-right", "bottom-left", "bottom-right"};
        int i = 0;
        for (const uint8_t* w : want) {
            const uint8_t* p = &px[(size_t(at[i][1]) * size_t(t ? 64 : 960) + at[i][0]) * 4];
            bool same = true;
            for (int k = 0; k < 3; k++) same = same && std::abs(int(p[k]) - int(w[k])) <= 2;
            if (!same) {
                char b[192];
                std::snprintf(b, sizeof b, "%s: %s is %d,%d,%d, not %d,%d,%d", step.c_str(), names[i], p[0], p[1], p[2],
                              w[0], w[1], w[2]);
                bad.push_back(b);
            }
            i++;
        }
    };
    const float clear_black[4] = {0, 0, 0, 1};

    // UI.Mask nested two deep, the passes as UnityEngine.UI.MaskUtilities and StencilMaterial make them.
    dev->set_render_target(rt.get(), ds.get());
    dev->clear(true, clear_black, true, 0, true, 0);
    draw_quad(-1, -1, 0, 1, white, state(Always, Replace, 1, 255, 255, false));  // push 1: the left half
    draw_quad(-1, -1, 1, 1, red, state(Equal, Keep, 1, 1, 0));                    // a child of 1
    draw_quad(-1, 0, 1, 1, white, state(Equal, Replace, 3, 1, 3, false));         // push 2: the top half, inside 1
    draw_quad(-1, -1, 1, 1, green, state(Equal, Keep, 3, 3, 0));                  // a child of 2
    draw_quad(-1, 0, 1, 1, white, state(Equal, Replace, 1, 1, 3, false));         // pop 2
    draw_quad(-1, -1, 0, 1, white, state(Always, Zero, 1, 255, 255, false));      // pop 1
    draw_quad(-1, -1, 1, 1, white, state(NotEqual, Keep, 0, 255, 0));             // anything not popped: white
    expect(rt.get(), "UI.Mask push/child/pop", {green, black, red, black});

    // A stencil-only clear in the middle of a scene, then IncrWrap and Invert.
    dev->set_render_target(rt.get(), ds.get());
    dev->clear(true, clear_black, false, 0, false, 0);
    dev->clear(false, clear_black, false, 0, true, 5);
    draw_quad(0, -1, 1, 1, white, state(Always, IncrWrap, 0, 255, 255, false));  // the right half: 6
    draw_quad(-1, -1, 1, 0, white, state(Always, Invert, 0, 255, 255, false));   // the bottom half: 250, 249
    draw_quad(-1, -1, 1, 1, grey, state(Equal, Keep, 5, 255, 0));
    draw_quad(-1, -1, 1, 1, cyan, state(Equal, Keep, 6, 255, 0));
    draw_quad(-1, -1, 1, 1, yellow, state(Equal, Keep, 250, 255, 0));
    draw_quad(-1, -1, 1, 1, magenta, state(Equal, Keep, 249, 255, 0));
    expect(rt.get(), "stencil clear to 5, IncrWrap, Invert", {grey, cyan, yellow, magenta});

    // Lazy clears (RADICAL_GXM_LAZY_CLEARS=1, docs/vita-engine.md; the same results with them off): a stencil clear to 0 waits for a draw that uses
    // stencil, a draw without stencil leaves it waiting, and one with stencil gets it first.
    dev->set_render_target(rt.get(), ds.get());
    dev->clear(true, clear_black, false, 0, false, 0);
    draw_quad(-1, -1, 1, 1, white, state(Always, Replace, 5, 255, 255, false));  // stencil 5 everywhere
    dev->clear(false, clear_black, false, 0, true, 0);
    {
        gfx::PipelineState plain = state(Always, Keep, 0, 255, 0);
        plain.stencil.enabled = false;
        draw_quad(-1, 0, 0, 1, blue, plain);  // the top-left quadrant, no stencil
    }
    draw_quad(0, -1, 1, 1, green, state(Equal, Keep, 0, 255, 0));  // the right half where stencil is 0
    expect(rt.get(), "lazy stencil clear, drawn before the first stencil draw", {blue, green, black, green});

    // ... and across a scene split: the cleared stencil reads 0 in the next scene, also while depth stays live there.
    for (int depth_live = 0; depth_live < 2; depth_live++) {
        dev->set_render_target(rt.get(), ds.get());
        dev->clear(true, clear_black, true, 0, false, 0);
        gfx::PipelineState mark = state(Always, Replace, 5, 255, 255, false);
        if (depth_live) {
            mark.ztest = 8;
            mark.zwrite = true;
        }
        draw_quad(-1, -1, 1, 1, white, mark, 0.25f);
        dev->clear(false, clear_black, false, 0, true, 0);
        dev->set_render_target(bare.get(), nullptr);  // the scene ends with the clear still waiting
        dev->clear(true, clear_black, false, 0, false, 0);
        dev->set_render_target(rt.get(), ds.get());
        draw_quad(-1, -1, 1, 1, green, state(Equal, Keep, 0, 255, 0));
        expect(rt.get(), std::string("lazy stencil clear across a split") + (depth_live ? ", depth live" : ""),
               {green, green, green, green});
    }

    // Colour: a full clear replaced by another before any draw, a repeated clear of a target that holds that colour,
    // and the same clear after a draw went into it.
    {
        const float red_f[4] = {1, 0, 0, 1}, blue_f[4] = {0, 0, 1, 1};
        dev->set_render_target(bare.get(), nullptr);
        dev->clear(true, red_f, false, 0, false, 0);
        dev->clear(true, blue_f, false, 0, false, 0);
        expect(bare.get(), "a full colour clear replaced by a later one", {blue, blue, blue, blue});
        dev->set_render_target(bare.get(), nullptr);
        dev->clear(true, blue_f, false, 0, false, 0);
        expect(bare.get(), "a repeated colour clear", {blue, blue, blue, blue});
        dev->set_render_target(bare.get(), nullptr);
        gfx::PipelineState plain = state(Always, Keep, 0, 255, 0);
        plain.stencil.enabled = false;
        draw_quad(-1, 0, 0, 1, green, plain);
        expect(bare.get(), "a draw over the cleared colour", {green, blue, blue, blue});
        dev->set_render_target(bare.get(), nullptr);
        dev->clear(true, blue_f, false, 0, false, 0);
        expect(bare.get(), "the same colour cleared after a draw", {blue, blue, blue, blue});
    }

    // Which face each state reaches. The left triangle is clockwise on the target (y down), the right one
    // counter-clockwise. D3D's front faces are the clockwise ones unless front_ccw, which the renderer sets while
    // drawing into a texture (Unity's projection flip there turns the winding). Each case runs on the render target
    // and on the back buffer (its own S8D24 surface), with front_ccw false and true:
    // - two-sided stencil: front faces Replace (7), back faces Zero, the stencil starting at 1, then red where 7 and
    //   green where 0;
    // - Cull Back, then Cull Front: only the front, then only the back face draws.
    const float left_tri[6] = {-0.9f, 0.9f, -0.1f, 0.9f, -0.9f, -0.9f};  // clockwise on the target
    const float right_tri[6] = {0.1f, 0.9f, 0.1f, -0.9f, 0.9f, 0.9f};    // counter-clockwise
    // (16,16) is inside the left triangle, (48,16) inside the right one; the bottom centres are outside both.
    for (int target = 0; target < 2; target++) {
        gfx::Texture* color = target == 0 ? rt.get() : nullptr;
        gfx::Texture* depth = target == 0 ? ds.get() : nullptr;
        for (int ccw = 0; ccw < 2; ccw++) {
            const std::string where = std::string(target == 0 ? "render target" : "back buffer") +
                                      (ccw ? ", front_ccw" : "");
            const uint8_t* cw_face = ccw ? green : red;  // what the clockwise (left) triangle should leave
            const uint8_t* ccw_face = ccw ? red : green;
            dev->set_render_target(color, depth);
            dev->clear(true, clear_black, true, 0, true, 1);
            gfx::PipelineState two = state(Always, Replace, 7, 255, 255, false);
            two.stencil.back.pass = Zero;
            two.front_ccw = ccw != 0;
            draw(std::vector<float>(left_tri, left_tri + 6), white, two);
            draw(std::vector<float>(right_tri, right_tri + 6), white, two);
            draw_quad(-1, -1, 1, 1, red, state(Equal, Keep, 7, 255, 0));
            draw_quad(-1, -1, 1, 1, green, state(Equal, Keep, 0, 255, 0));
            expect(color, "two-sided (front Replace 7, back Zero), " + where, {cw_face, ccw_face, black, black});

            for (uint8_t cull = 2; cull >= 1; cull--) {  // ShaderLab's CullMode: 1 Front, 2 Back
                dev->set_render_target(color, depth);
                dev->clear(true, clear_black, true, 0, true, 0);
                gfx::PipelineState st = state(Always, Keep, 0, 255, 0);
                st.stencil.enabled = false;
                st.cull = cull;
                st.front_ccw = ccw != 0;
                draw(std::vector<float>(left_tri, left_tri + 6), white, st);
                draw(std::vector<float>(right_tri, right_tri + 6), white, st);
                const bool cw_drawn = (cull == 2) != (ccw != 0);  // Back keeps the front face
                expect(color, std::string(cull == 2 ? "Cull Back, " : "Cull Front, ") + where,
                       {cw_drawn ? white : black, cw_drawn ? black : white, black, black});
            }
        }
    }

    // A depth target no stencil draw has used yet: a camera's clear (stencil 0) and plain draws make no stencil call.
    // Then its first mask starts mid-scene, and its stencil survives a switch to another target and back, as D3D11
    // keeps it (GXM stores and reloads the surface from the first stencil use on).
    auto ds2 = dev->create_texture(dd);
    gfx::PipelineState plain = state(Always, Keep, 0, 255, 0);
    plain.stencil.enabled = false;
    if (!ds2) {
        bad.push_back("target switch: no second depth target");
    } else {
        dev->set_render_target(rt.get(), ds2.get());
        draw_quad(-1, -1, 1, 1, black, plain);  // sets back what the steps above left
        const size_t calls = gfx::gxm::memory_stats().stencil_state_calls;
        dev->clear(true, clear_black, true, 0, true, 0);
        draw_quad(-1, -1, 1, 1, blue, plain);
        const size_t plain_calls = gfx::gxm::memory_stats().stencil_state_calls - calls;
        if (plain_calls) bad.push_back("clear and plain draws on an unused surface: " + std::to_string(plain_calls) +
                                       " stencil state calls");
        draw_quad(-1, -1, 0, 1, white, state(Always, Replace, 1, 255, 255, false));  // push: the left half
        dev->set_render_target(bare.get(), nullptr);
        dev->clear(true, clear_black, false, 0, false, 0);
        draw_quad(-1, -1, 1, 1, white, plain);
        dev->set_render_target(rt.get(), ds2.get());
        draw_quad(-1, -1, 1, 1, red, state(Equal, Keep, 1, 255, 0));
        draw_quad(-1, -1, 1, 1, green, state(Equal, Keep, 0, 255, 0));
        expect(rt.get(), "stencil kept across a target switch", {red, green, red, green});
        // A read-back splits the scene too; the stencil is still there after it.
        draw_quad(-1, -1, 1, 1, yellow, state(Equal, Keep, 1, 255, 0));
        expect(rt.get(), "stencil kept across a read-back", {yellow, green, yellow, green});
    }

    // Depth under a mask, on a third depth target no stencil draw has used: an opaque quad writes depth over the left
    // half (z 0.5; reversed Z, so the background 0 is far), then the target's first mask (stencil 1 everywhere, no
    // depth test) begins in that scene, then a farther quad (z 0.25, GreaterEqual, stencil Equal 1) must fail the
    // depth test on the left and draw on the right. Before the fix the mask ended the scene and dropped the depth.
    // Then the same after a target switch: the first time, the scene that held the depth and the new stencil wasn't
    // storing, so the draw testing them is counted (lost_tests) and the surface keeps both from then on; the second
    // time it must draw as D3D11 does.
    auto ds3 = dev->create_texture(dd);
    if (!ds3) {
        bad.push_back("depth under a mask: no third depth target");
    } else {
        gfx::PipelineState opaque = plain;
        opaque.ztest = 8;  // Always
        opaque.zwrite = true;
        gfx::PipelineState mask = state(Always, Replace, 1, 255, 255, false);
        gfx::PipelineState behind = state(Equal, Keep, 1, 255, 0);
        behind.ztest = 7;  // GreaterEqual: Unity's LEqual with reversed Z
        auto round = [&](const char* step, const char* split_step, const uint8_t* after) {
            dev->set_render_target(rt.get(), ds3.get());
            dev->clear(true, clear_black, true, 0, true, 0);
            draw_quad(-1, -1, 0, 1, blue, opaque, 0.5f);
            draw_quad(-1, -1, 1, 1, white, mask);
            draw_quad(-1, -1, 1, 1, red, behind, 0.25f);
            expect(rt.get(), step, {blue, red, blue, red});
            dev->set_render_target(bare.get(), nullptr);
            draw_quad(-1, -1, 1, 1, white, plain);
            dev->set_render_target(rt.get(), ds3.get());
            draw_quad(-1, -1, 1, 1, green, behind, 0.25f);
            expect(rt.get(), split_step, {blue, after, blue, after});
        };
        const size_t lost = gfx::gxm::memory_stats().lost_tests;
        // The first time the split drops depth and stencil: nothing passes stencil Equal 1, the right stays red.
        round("depth test under a new mask", "first split after a new mask (dropped, counted)", red);
        const size_t lost_first = gfx::gxm::memory_stats().lost_tests - lost;
        if (lost_first != 1)
            bad.push_back("first split after a new mask: " + std::to_string(lost_first) + " lost tests counted, not 1");
        round("depth test under a mask, kept surface", "depth and stencil kept across a target switch", green);
        if (gfx::gxm::memory_stats().lost_tests - lost != lost_first) bad.push_back("a kept surface still lost a test");
    }

    // Depth alone, on a D16 target (no stencil bits) whose scenes split between a depth write and a depth test: the
    // first time the test is counted and the surface keeps depth from then on; the second time it fails as it must.
    gfx::TextureDesc d16 = cd;
    d16.format = gfx::Format::D16;
    auto ds4 = dev->create_texture(d16);
    if (!ds4) {
        bad.push_back("depth across a split: no D16 target");
    } else {
        gfx::PipelineState opaque = plain;
        opaque.ztest = 8;
        opaque.zwrite = true;
        gfx::PipelineState behind = plain;
        behind.ztest = 7;
        behind.zwrite = false;
        const size_t lost = gfx::gxm::memory_stats().lost_tests;
        for (int i = 0; i < 2; i++) {
            dev->set_render_target(rt.get(), ds4.get());
            dev->clear(true, clear_black, true, 0, false, 0);
            draw_quad(-1, -1, 0, 1, blue, opaque, 0.5f);
            dev->set_render_target(bare.get(), nullptr);
            draw_quad(-1, -1, 1, 1, white, plain);
            dev->set_render_target(rt.get(), ds4.get());
            draw_quad(-1, -1, 1, 1, red, behind, 0.25f);
            if (i == 1) expect(rt.get(), "depth kept across a target switch (D16)", {blue, red, blue, red});
            else dev->set_render_target(nullptr, nullptr);
        }
        const size_t counted = gfx::gxm::memory_stats().lost_tests - lost;
        if (counted != 1) bad.push_back("depth across a split (D16): " + std::to_string(counted) + " lost tests, not 1");
    }

    // No depth target: stencil state changes nothing, as with no D3D11 stencil view.
    dev->set_render_target(bare.get(), nullptr);
    dev->clear(true, clear_black, true, 0, true, 0);
    draw_quad(-1, -1, 1, 1, blue, state(Never, Replace, 1, 255, 255));
    expect(bare.get(), "a colour target with no depth target ignores stencil", {blue, blue, blue, blue});

    dev->set_render_target(nullptr, nullptr);
    std::string list;
    for (const std::string& b : bad) list += "; " + b;
    check(bad.empty(), "stencil: UI.Mask nesting, mid-scene stencil clear, wrap and invert, two-sided and culling on "
                       "both windings (render target and back buffer), kept across a "
                       "target switch and a read-back, no calls without a stencil user, depth under a new mask, depth "
                       "and stencil kept after a counted split, no depth target" + list);
}

void probe_depth_shadow(gfx::Device* dev) {
    const char* vs_src =
        "void main(float3 position : POSITION, out float4 o : POSITION) { o = float4(position, 1.0); }\n";
    const char* fs_depth_src = "float4 main() : COLOR { return float4(0.0, 0.0, 0.0, 0.0); }\n";
    const char* vs_uv_src =
        "void main(float2 p : POSITION, out float4 o : POSITION, out float2 uv : TEXCOORD0) {\n"
        "    o = float4(p, 0.0, 1.0);\n"
        "    uv = p * float2(0.5, -0.5) + 0.5;\n"
        "}\n";
    // On SGX543 a direct depth-to-grey copy can expose the low byte of the float (0.4f -> 205).
    // Check both the depth and its complement so the shader has to use the sample numerically.
    const char* fs_sample_src =
        "uniform sampler2D depthTex;\n"
        "float4 main(float2 uv : TEXCOORD0) : COLOR {\n"
        "    float d = ((half4)tex2D(depthTex, uv)).x;\n"
        "    return float4(d, 1.0 - d, 0.0, 1.0);\n"
        "}\n";
    const char* fs_sample_f32_src =
        "uniform sampler2D depthTex;\n"
        "float4 main(float2 uv : TEXCOORD0) : COLOR {\n"
        "    float d = f1tex2D(depthTex, uv);\n"
        "    return float4(d, 1.0 - d, 0.0, 1.0);\n"
        "}\n";
    gfx::gxm::CompileResult cv, cf, sv, sf, sff;
    if (!gfx::gxm::compile(gfx::Stage::Vertex, vs_src, {}, cv) ||
        !gfx::gxm::compile(gfx::Stage::Fragment, fs_depth_src, {}, cf) ||
        !gfx::gxm::compile(gfx::Stage::Vertex, vs_uv_src, {}, sv) ||
        !gfx::gxm::compile(gfx::Stage::Fragment, fs_sample_src, {}, sf) ||
        !gfx::gxm::compile(gfx::Stage::Fragment, fs_sample_f32_src, {}, sff)) {
        RERROR("probe", "depth_shadow compile logs: cv=%s cf=%s sv=%s sf=%s sff=%s",
               cv.log.c_str(), cf.log.c_str(), sv.log.c_str(), sf.log.c_str(), sff.log.c_str());
        check(false, "depth_shadow probe: shaders failed to compile");
        return;
    }
    gfx::ProgramLayout slay;
    slay.textures = {{"depthTex", 0, 0}};
    auto vp = dev->create_program(gfx::Stage::Vertex, cv.gxp.data(), cv.gxp.size());
    auto fp = dev->create_program(gfx::Stage::Fragment, cf.gxp.data(), cf.gxp.size());
    auto svp = dev->create_program(gfx::Stage::Vertex, sv.gxp.data(), sv.gxp.size());
    auto sfp = dev->create_program(gfx::Stage::Fragment, sf.gxp.data(), sf.gxp.size(), &slay);
    auto sfp_f32 = dev->create_program(gfx::Stage::Fragment, sff.gxp.data(), sff.gxp.size(), &slay);
    if (!vp || !fp || !svp || !sfp || !sfp_f32) {
        check(false, "depth_shadow probe: create_program failed");
        return;
    }
    gfx::TextureDesc cd{64, 64, 1, gfx::Format::RGBA8, true};
    auto col_rt = dev->create_texture(cd);
    constexpr float tri[6] = {-1, -1, -1, 3, 3, -1};
    auto tri_vb = dev->create_buffer(gfx::BufferKind::Vertex, sizeof tri, tri, gfx::BufferUsage::Static);

    auto depth_matches = [](const uint8_t* pixel, int expected) {
        return std::abs(int(pixel[0]) - expected) <= 3 && std::abs(int(pixel[1]) - (255 - expected)) <= 3;
    };
    auto test_fmt = [&](const char* name, gfx::Format fmt, bool with_color) {
        gfx::TextureDesc dd{64, 64, 1, fmt, true};
        dd.sample_depth = true;
        auto ds = dev->create_texture(dd);
        if (!ds) {
            check(false, std::string(name) + " depth texture creation");
            return;
        }
        dev->retain_depth(ds.get());
        dev->set_render_target(with_color ? col_rt.get() : nullptr, ds.get());
        const float zero[4] = {0, 0, 0, 0};
        dev->clear(with_color, zero, true, 0.0f, false, 0);
        // Left half z=0.25, right half z=0.75 (reversed-Z GreaterEqual)
        const float verts[12 * 3] = {
            -1, -1, 0.25f,  0, -1, 0.25f,  -1, 1, 0.25f,
             0, -1, 0.25f,  0,  1, 0.25f,  -1, 1, 0.25f,
             0, -1, 0.75f,  1, -1, 0.75f,   0, 1, 0.75f,
             1, -1, 0.75f,  1,  1, 0.75f,   0, 1, 0.75f,
        };
        auto vb = dev->create_buffer(gfx::BufferKind::Vertex, sizeof verts, verts, gfx::BufferUsage::Static);
        gfx::DrawCall dc;
        dc.vs = vp.get();
        dc.ps = fp.get();
        dc.state.ztest = 7;
        dc.state.zwrite = true;
        dc.state.cull = 0;
        dc.state.blend.write_mask = with_color ? 15 : 0;
        gfx::VertexAttrib a{gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 3, 0, 0};
        dc.attribs = &a;
        dc.attrib_count = dc.stream_count = 1;
        dc.streams[0] = {vb.get(), 12, 0};
        dc.index_count = 12;
        dev->draw(dc);

        gfx::Texture* snap = dev->snapshot_depth(ds.get());
        if (!snap) {
            check(false, std::string(name) + " depth snapshot");
            return;
        }
        dev->set_render_target(nullptr, nullptr);
        dev->set_viewport({0, 0, 64, 64});
        dev->clear(true, zero, false, 0, false, 0);
        dev->set_texture(gfx::Stage::Fragment, 0, snap);
        dev->set_sampler(gfx::Stage::Fragment, 0, {gfx::Filter::Point, gfx::Wrap::Clamp, gfx::Wrap::Clamp});
        gfx::DrawCall sc;
        sc.vs = svp.get();
        sc.ps = fmt == gfx::Format::D16 ? sfp.get() : sfp_f32.get();
        sc.state.ztest = 8;
        sc.state.zwrite = false;
        sc.state.cull = 0;
        gfx::VertexAttrib sa{gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 2, 0, 0};
        sc.attribs = &sa;
        sc.attrib_count = sc.stream_count = 1;
        sc.streams[0] = {tri_vb.get(), 8, 0};
        sc.index_count = 3;
        dev->draw(sc);
        std::vector<uint8_t> px;
        bool ok = false;
        if (dev->read_pixels(nullptr, 0, 0, 64, 64, px) && px.size() == 64 * 64 * 4) {
            const auto* left = &px[(32 * 64 + 16) * 4];
            const auto* right = &px[(32 * 64 + 48) * 4];
            RLOG("probe", "depth_shadow %s: left(64,191)=(%d,%d) right(191,64)=(%d,%d)",
                 name, left[0], left[1], right[0], right[1]);
            ok = depth_matches(left, 64) && depth_matches(right, 191);
        }
        check(ok, std::string(name) + " depth sampling");
    };
    test_fmt("D24S8+color", gfx::Format::D24S8, true);
    test_fmt("D32F-depthonly", gfx::Format::D32F, false);
    test_fmt("D16-depthonly", gfx::Format::D16, false);

    // Also test kLegacyPrepassFragmentCg directly with known normals, depths, and shadowMap!
    {
        struct CgConst {
            Matrix4 clip_to_world;
            Matrix4 cascade_w2c[4];
            Vector4 cascade_bias[4];
            Vector4 cascade_split[4];
            Matrix4 spot_w2c;
            Vector4 spot_bias;
            Vector4 point_shadow;
            Vector4 cascade_fade;
            Vector4 shadow_meta;
            Vector4 inv_map_sizes;
            Vector4 inv_target_and_point;
            Vector4 eye;
            Vector4 viewport;
            Vector4 luminance;
            Vector4 pass_meta;
            Vector4 light_source;
            Vector4 light_color;
            Vector4 light_cone;
        };
        gfx::ProgramLayout flay;
        auto add = [&](const char* nm, size_t off, size_t bytes) {
            flay.constants.push_back({nm, 0, int(off), int(bytes)});
        };
        add("clipToWorld", offsetof(CgConst, clip_to_world), sizeof(CgConst::clip_to_world));
        add("cascadeW2C", offsetof(CgConst, cascade_w2c), sizeof(CgConst::cascade_w2c));
        add("cascadeBias", offsetof(CgConst, cascade_bias), sizeof(CgConst::cascade_bias));
        add("cascadeSplit", offsetof(CgConst, cascade_split), sizeof(CgConst::cascade_split));
        add("spotW2C", offsetof(CgConst, spot_w2c), sizeof(CgConst::spot_w2c));
        add("spotBias", offsetof(CgConst, spot_bias), sizeof(CgConst::spot_bias));
        add("pointShadow", offsetof(CgConst, point_shadow), sizeof(CgConst::point_shadow));
        add("cascadeFade", offsetof(CgConst, cascade_fade), sizeof(CgConst::cascade_fade));
        add("shadowMeta", offsetof(CgConst, shadow_meta), sizeof(CgConst::shadow_meta));
        add("invMapSizes", offsetof(CgConst, inv_map_sizes), sizeof(CgConst::inv_map_sizes));
        add("invTargetAndPoint", offsetof(CgConst, inv_target_and_point), sizeof(CgConst::inv_target_and_point));
        add("eye", offsetof(CgConst, eye), sizeof(CgConst::eye));
        add("viewport", offsetof(CgConst, viewport), sizeof(CgConst::viewport));
        add("luminance", offsetof(CgConst, luminance), sizeof(CgConst::luminance));
        add("passMeta", offsetof(CgConst, pass_meta), sizeof(CgConst::pass_meta));
        add("lightSource", offsetof(CgConst, light_source), sizeof(CgConst::light_source));
        add("lightColor", offsetof(CgConst, light_color), sizeof(CgConst::light_color));
        add("lightCone", offsetof(CgConst, light_cone), sizeof(CgConst::light_cone));
        flay.textures = {{"normals", 0, 0}, {"depths", 1, 1}, {"shadowMap", 2, 2}, {"spotMap", 3, 3}, {"pointMap", 4, 4}};
        gfx::gxm::CompileResult pv, pf, pfc, pfu;
        const bool prepass_ok =
            gfx::gxm::compile(gfx::Stage::Vertex, gfx::gxm::kLegacyPrepassVertexCg, {}, pv) &&
            gfx::gxm::compile(gfx::Stage::Fragment, gfx::gxm::kLegacyPrepassFragmentCg, {}, pf) &&
            gfx::gxm::compile(gfx::Stage::Fragment, gfx::gxm::kLegacyPrepassCopyFragmentCg, {}, pfc) &&
            gfx::gxm::compile(gfx::Stage::Fragment, gfx::gxm::kLegacyPrepassUnshadowedFragmentCg, {}, pfu);
        if (!prepass_ok) {
            RERROR("probe", "legacy prepass compile logs: pv=%s pf=%s pfc=%s pfu=%s",
                   pv.log.c_str(), pf.log.c_str(), pfc.log.c_str(), pfu.log.c_str());
            check(false, "legacy prepass shaders compiled");
        }
        if (prepass_ok) {
            auto pvp = dev->create_program(gfx::Stage::Vertex, pv.gxp.data(), pv.gxp.size());
            auto pfp = dev->create_program(gfx::Stage::Fragment, pf.gxp.data(), pf.gxp.size(), &flay);
            auto pfp_copy = dev->create_program(gfx::Stage::Fragment, pfc.gxp.data(), pfc.gxp.size(), &flay);
            auto pfp_unsh = dev->create_program(gfx::Stage::Fragment, pfu.gxp.data(), pfu.gxp.size(), &flay);
            gfx::TextureDesc dd{64, 64, 1, gfx::Format::D24S8, true};
            dd.sample_depth = true;
            auto gbuf_d = dev->create_texture(dd);
            gfx::TextureDesc sd{64, 64, 1, gfx::Format::D32F, true};
            sd.sample_depth = true;
            auto smap = dev->create_texture(sd);
            dev->retain_depth(gbuf_d.get());
            dev->retain_depth(smap.get());
            const float nrm[4] = {0.5f, 1.0f, 0.5f, 0.0f};
            dev->set_render_target(col_rt.get(), gbuf_d.get());
            dev->clear(true, nrm, true, 0.5f, false, 0);
            const float q5[6 * 3] = {-1, -1, 0.5f, 1, -1, 0.5f, -1, 1, 0.5f, 1, -1, 0.5f, 1, 1, 0.5f, -1, 1, 0.5f};
            auto vb5 = dev->create_buffer(gfx::BufferKind::Vertex, sizeof q5, q5, gfx::BufferUsage::Static);
            gfx::DrawCall dc;
            dc.vs = vp.get();
            dc.ps = fp.get();
            dc.state.ztest = 7;
            dc.state.zwrite = true;
            dc.state.cull = 0;
            dc.state.blend.write_mask = 0;
            gfx::VertexAttrib a{gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 3, 0, 0};
            dc.attribs = &a;
            dc.attrib_count = dc.stream_count = 1;
            dc.streams[0] = {vb5.get(), 12, 0};
            dc.index_count = 6;
            dev->draw(dc);
            // Fill shadow map: left half z=0.75 (occludes 0.5), right half z=0.25 (behind 0.5)
            dev->set_render_target(nullptr, smap.get());
            const float z0[4] = {0, 0, 0, 0};
            dev->clear(false, z0, true, 0.0f, false, 0);
            const float svs[12 * 3] = {
                -1, -1, 0.75f, 0, -1, 0.75f, -1, 1, 0.75f, 0, -1, 0.75f, 0, 1, 0.75f, -1, 1, 0.75f,
                 0, -1, 0.25f, 1, -1, 0.25f,  0, 1, 0.25f, 1, -1, 0.25f, 1, 1, 0.25f,  0, 1, 0.25f,
            };
            auto svb = dev->create_buffer(gfx::BufferKind::Vertex, sizeof svs, svs, gfx::BufferUsage::Static);
            dc.streams[0] = {svb.get(), 12, 0};
            dc.index_count = 12;
            dev->draw(dc);

            gfx::Texture* dsnap = dev->snapshot_depth(gbuf_d.get());
            gfx::Texture* ssnap = dev->snapshot_depth(smap.get());
            dev->set_render_target(nullptr, nullptr);
            dev->set_viewport({0, 0, 64, 64});
            dev->clear(true, z0, false, 0, false, 0);
            const gfx::Sampler pc{gfx::Filter::Point, gfx::Wrap::Clamp, gfx::Wrap::Clamp};
            dev->set_texture(gfx::Stage::Fragment, 0, col_rt.get());
            dev->set_sampler(gfx::Stage::Fragment, 0, pc);
            dev->set_texture(gfx::Stage::Fragment, 1, dsnap);
            dev->set_sampler(gfx::Stage::Fragment, 1, pc);
            dev->set_texture(gfx::Stage::Fragment, 2, ssnap);
            dev->set_sampler(gfx::Stage::Fragment, 2, pc);
            dev->set_texture(gfx::Stage::Fragment, 3, ssnap);
            dev->set_sampler(gfx::Stage::Fragment, 3, pc);
            dev->set_texture(gfx::Stage::Fragment, 4, ssnap);
            dev->set_sampler(gfx::Stage::Fragment, 4, pc);
            CgConst cb{};
            cb.clip_to_world = Matrix4::identity();
            cb.cascade_w2c[0] = Matrix4::identity();
            cb.cascade_bias[0] = {0.0f, 0.0f, 64.0f, 0.0f};
            cb.shadow_meta = {1.0f, 0.0f, 0.0f, 0.0f};
            cb.inv_map_sizes = {1.0f / 64.0f, 1.0f / 64.0f, 1.0f / 64.0f, 1.0f / 64.0f};
            cb.inv_target_and_point = {1.0f / 64.0f, 1.0f / 64.0f, 1.0f / 64.0f, 1.0f / 64.0f};
            cb.eye = {0.0f, 10.0f, 0.0f, 10.0f / 100.0f};
            cb.viewport = {0.0f, 0.0f, 64.0f, 64.0f};
            cb.luminance = {0.22f, 0.707f, 0.071f, 0.0f};
            cb.pass_meta = {1.0f, 1.0f, 0.0f, 1.0f};
            cb.light_source = {0.0f, 1.0f, 0.0f, 0.0f};
            cb.light_color = {1.0f, 1.0f, 1.0f, 0.5f};  // 0.5 strength: shadowed=128, lit=255, dead-draw=0!
            auto run_prepass = [&](const char* tag) {
                dev->set_render_target(nullptr, nullptr);
                dev->set_viewport({0, 0, 64, 64});
                dev->clear(true, z0, false, 0, false, 0);
                dev->set_texture(gfx::Stage::Fragment, 0, col_rt.get());
                dev->set_sampler(gfx::Stage::Fragment, 0, pc);
                dev->set_texture(gfx::Stage::Fragment, 1, dsnap);
                dev->set_sampler(gfx::Stage::Fragment, 1, pc);
                dev->set_texture(gfx::Stage::Fragment, 2, ssnap);
                dev->set_sampler(gfx::Stage::Fragment, 2, pc);
                dev->set_texture(gfx::Stage::Fragment, 3, ssnap);
                dev->set_sampler(gfx::Stage::Fragment, 3, pc);
                dev->set_texture(gfx::Stage::Fragment, 4, ssnap);
                dev->set_sampler(gfx::Stage::Fragment, 4, pc);
                dev->set_constants(gfx::Stage::Fragment, 0, &cb, sizeof cb);
                gfx::DrawCall sc;
                sc.vs = pvp.get();
                sc.ps = pfp.get();
                sc.state.ztest = 8;
                sc.state.zwrite = false;
                sc.state.cull = 0;
                gfx::VertexAttrib sa{gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 2, 0, 0};
                sc.attribs = &sa;
                sc.attrib_count = sc.stream_count = 1;
                sc.streams[0] = {tri_vb.get(), 8, 0};
                sc.index_count = 3;
                dev->draw(sc);
                std::vector<uint8_t> px;
                bool ok = false;
                if (dev->read_pixels(nullptr, 0, 0, 64, 64, px) && px.size() == 64 * 64 * 4) {
                    size_t li = (32 * 64 + 16) * 4, ri = (32 * 64 + 48) * 4;
                    ok = std::abs(int(px[li]) - 128) <= 3 && std::abs(int(px[ri]) - 255) <= 3;
                    RLOG("probe", "depth_shadow %s: left=(%d,%d,%d,%d) right=(%d,%d,%d,%d)",
                         tag, px[li], px[li + 1], px[li + 2], px[li + 3], px[ri], px[ri + 1], px[ri + 2], px[ri + 3]);
                }
                check(ok, std::string("legacy prepass directional shadow (") + tag + ")");
            };
            run_prepass("prepass-1tile");
            // 4 cascades (tiles=4, stable=1): left -> tile 0 (shadowMap x 0..31 = 0.75 -> 128), right -> tile 1 (x 32..63 = 0.25 -> 255)
            cb.shadow_meta = {4.0f, 1.0f, 0.0f, 0.0f};
            cb.cascade_fade = {0.0f, 10.0f, 0.0f, 0.0f};
            cb.cascade_w2c[0] = Matrix4::identity();
            cb.cascade_w2c[1] = Matrix4::identity();
            cb.cascade_w2c[2] = Matrix4::identity();
            cb.cascade_w2c[3] = Matrix4::identity();
            cb.cascade_bias[0] = {0.0f, 0.0f, 32.0f, 0.0f};
            cb.cascade_bias[1] = {0.0f, 0.0f, 32.0f, 0.0f};
            cb.cascade_bias[2] = {0.0f, 0.0f, 32.0f, 0.0f};
            cb.cascade_bias[3] = {0.0f, 0.0f, 32.0f, 0.0f};
            cb.cascade_split[0] = {-0.5f, 0.0f, 0.5f, 0.25f};
            cb.cascade_split[1] = { 0.5f, 0.0f, 0.5f, 0.25f};
            run_prepass("prepass-4tile-s1");
            // 4 cascades (tiles=4, stable=0 CloseFit): dot((1,0,0), world) < 0 -> tile 0, < 1 -> tile 1
            cb.shadow_meta = {4.0f, 0.0f, 0.0f, 0.0f};
            cb.cascade_fade = {0.0f, 0.0f, 0.0f, 1.0f};
            cb.cascade_split[0] = {1.0f, 0.0f, 0.0f, 0.0f};
            cb.cascade_split[1] = {1.0f, 0.0f, 0.0f, 2.0f};
            run_prepass("prepass-4tile-s0");
            // Verify all 4 cascade quadrants (tile 0=TL shadowed, tile 1=TR lit, tile 2=BL shadowed, tile 3=BR lit)!
            {
                // Fill smap 4 quadrants: t0(TL)=0.75 (shadowed), t1(TR)=0.25 (lit), t2(BL)=0.75 (shadowed), t3(BR)=0.25 (lit)
                dev->set_render_target(nullptr, smap.get());
                dev->clear(false, z0, true, 0.0f, false, 0);
                const float qz[4] = {0.75f, 0.25f, 0.75f, 0.25f};
                for (int t = 0; t < 4; ++t) {
                    dev->set_viewport({(t & 1) * 32, (t >> 1) * 32, 32, 32});
                    const float qv[6 * 3] = {
                        -1, -1, qz[t], 1, -1, qz[t], -1, 1, qz[t],
                         1, -1, qz[t], 1,  1, qz[t], -1, 1, qz[t],
                    };
                    auto qvb = dev->create_buffer(gfx::BufferKind::Vertex, sizeof qv, qv, gfx::BufferUsage::Static);
                    dc.streams[0] = {qvb.get(), 12, 0};
                    dc.index_count = 6;
                    dev->draw(dc);
                }
                gfx::Texture* qsnap = dev->snapshot_depth(smap.get());
                // Map the 4 screen quadrants to tiles 0, 1, 2, 3 via cascade_split spheres:
                // TL: (-0.5, +0.5, 0.5) -> tile 0 (shadowed=128)
                // TR: (+0.5, +0.5, 0.5) -> tile 1 (lit=255)
                // BL: (-0.5, -0.5, 0.5) -> tile 2 (shadowed=128)
                // BR: (+0.5, -0.5, 0.5) -> tile 3 (lit=255)
                cb.shadow_meta = {4.0f, 1.0f, 0.0f, 0.0f};
                cb.cascade_fade = {0.0f, 10.0f, 0.0f, 0.0f};
                cb.cascade_bias[0] = cb.cascade_bias[1] = cb.cascade_bias[2] = cb.cascade_bias[3] = {0, 0, 32, 0};
                cb.cascade_split[0] = {-0.5f,  0.5f, 0.5f, 0.2f};
                cb.cascade_split[1] = { 0.5f,  0.5f, 0.5f, 0.2f};
                cb.cascade_split[2] = {-0.5f, -0.5f, 0.5f, 0.2f};
                cb.cascade_split[3] = { 0.5f, -0.5f, 0.5f, 0.2f};
                dev->set_render_target(nullptr, nullptr);
                dev->set_viewport({0, 0, 64, 64});
                dev->clear(true, z0, false, 0, false, 0);
                dev->set_texture(gfx::Stage::Fragment, 0, col_rt.get());
                dev->set_sampler(gfx::Stage::Fragment, 0, pc);
                dev->set_texture(gfx::Stage::Fragment, 1, dsnap);
                dev->set_sampler(gfx::Stage::Fragment, 1, pc);
                dev->set_texture(gfx::Stage::Fragment, 2, qsnap);
                dev->set_sampler(gfx::Stage::Fragment, 2, pc);
                dev->set_constants(gfx::Stage::Fragment, 0, &cb, sizeof cb);
                gfx::DrawCall sc;
                sc.vs = pvp.get();
                sc.ps = pfp.get();
                sc.state.ztest = 8;
                sc.state.zwrite = false;
                sc.state.cull = 0;
                gfx::VertexAttrib sa{gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 2, 0, 0};
                sc.attribs = &sa;
                sc.attrib_count = sc.stream_count = 1;
                sc.streams[0] = {tri_vb.get(), 8, 0};
                sc.index_count = 3;
                dev->draw(sc);
                std::vector<uint8_t> px;
                bool quads_ok = false;
                if (dev->read_pixels(nullptr, 0, 0, 64, 64, px) && px.size() == 64 * 64 * 4) {
                    auto r_at = [&](int x, int y) { return int(px[(size_t(y) * 64 + size_t(x)) * 4]); };
                    const int tl = r_at(16, 16), tr = r_at(48, 16), bl = r_at(16, 48), br = r_at(48, 48);
                    RLOG("probe", "depth_shadow prepass-4quads: TL(128)=%d TR(255)=%d BL(128)=%d BR(255)=%d",
                         tl, tr, bl, br);
                    quads_ok = std::abs(tl - 128) <= 3 && std::abs(tr - 255) <= 3 &&
                               std::abs(bl - 128) <= 3 && std::abs(br - 255) <= 3;
                }
                check(quads_ok, "legacy prepass 4-cascade directional shadows (TL/TR/BL/BR)");
            }
            // Verify split copy-normals and unshadowed fragment shaders compile, run, and match expected output.
            {
                // Copy normals: should reproduce col_rt = (128, 255, 128, 0).
                dev->set_render_target(nullptr, nullptr);
                dev->set_viewport({0, 0, 64, 64});
                dev->clear(true, z0, false, 0, false, 0);
                dev->set_texture(gfx::Stage::Fragment, 0, col_rt.get());
                dev->set_sampler(gfx::Stage::Fragment, 0, pc);
                dev->set_constants(gfx::Stage::Fragment, 0, &cb, sizeof cb);
                gfx::DrawCall sc;
                sc.vs = pvp.get();
                sc.ps = pfp_copy.get();
                sc.state.ztest = 8;
                sc.state.zwrite = false;
                sc.state.cull = 0;
                gfx::VertexAttrib sa{gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 2, 0, 0};
                sc.attribs = &sa;
                sc.attrib_count = sc.stream_count = 1;
                sc.streams[0] = {tri_vb.get(), 8, 0};
                sc.index_count = 3;
                dev->draw(sc);
                std::vector<uint8_t> px;
                bool copy_ok = false;
                if (dev->read_pixels(nullptr, 0, 0, 64, 64, px) && px.size() == 64 * 64 * 4) {
                    size_t ci = (32 * 64 + 32) * 4;
                    copy_ok = std::abs(int(px[ci]) - 128) <= 3 && std::abs(int(px[ci + 1]) - 255) <= 3 &&
                              std::abs(int(px[ci + 2]) - 128) <= 3;
                }
                check(copy_ok, "legacy prepass copy-normals fragment shader");

                // Unshadowed directional light (n=(0,1,0), l=(0,1,0), hdr=1): full lit (255,255,255).
                dev->set_render_target(nullptr, nullptr);
                dev->set_viewport({0, 0, 64, 64});
                dev->clear(true, z0, false, 0, false, 0);
                dev->set_texture(gfx::Stage::Fragment, 0, col_rt.get());
                dev->set_sampler(gfx::Stage::Fragment, 0, pc);
                dev->set_texture(gfx::Stage::Fragment, 1, dsnap);
                dev->set_sampler(gfx::Stage::Fragment, 1, pc);
                cb.light_color = {1.0f, 1.0f, 1.0f, 0.0f};
                dev->set_constants(gfx::Stage::Fragment, 0, &cb, sizeof cb);
                sc.ps = pfp_unsh.get();
                dev->draw(sc);
                bool unsh_ok = false;
                if (dev->read_pixels(nullptr, 0, 0, 64, 64, px) && px.size() == 64 * 64 * 4) {
                    size_t ci = (32 * 64 + 32) * 4;
                    unsh_ok = std::abs(int(px[ci]) - 255) <= 3 && std::abs(int(px[ci + 1]) - 255) <= 3 &&
                              std::abs(int(px[ci + 2]) - 255) <= 3;
                }
                check(unsh_ok, "legacy prepass unshadowed fragment shader");
            }
            // Draw a flat quad at a distinct depth in each D32F atlas viewport using the real caster shader.
            {
                struct CasterConst {
                    Matrix4 object_to_world;
                    Matrix4 world_to_object;
                    Matrix4 world_to_clip;
                    Vector4 light_pos;
                    Vector4 light_fwd;
                    Vector4 shadow_bias;
                };
                gfx::ProgramLayout vlay;
                auto vadd = [&](const char* nm, size_t off, size_t bytes) {
                    vlay.constants.push_back({nm, 0, int(off), int(bytes)});
                };
                vadd("objectToWorld", offsetof(CasterConst, object_to_world), sizeof(CasterConst::object_to_world));
                vadd("worldToObject", offsetof(CasterConst, world_to_object), sizeof(CasterConst::world_to_object));
                vadd("worldToClip", offsetof(CasterConst, world_to_clip), sizeof(CasterConst::world_to_clip));
                vadd("lightPos", offsetof(CasterConst, light_pos), sizeof(CasterConst::light_pos));
                vadd("lightFwd", offsetof(CasterConst, light_fwd), sizeof(CasterConst::light_fwd));
                vadd("shadowBias", offsetof(CasterConst, shadow_bias), sizeof(CasterConst::shadow_bias));
                gfx::gxm::CompileResult ccv, ccf;
                if (gfx::gxm::compile(gfx::Stage::Vertex, gfx::gxm::kLegacyShadowCasterVertexCg, {}, ccv) &&
                    gfx::gxm::compile(gfx::Stage::Fragment, gfx::gxm::kLegacyShadowDepthFragmentCg, {}, ccf)) {
                    auto cvp = dev->create_program(gfx::Stage::Vertex, ccv.gxp.data(), ccv.gxp.size(), &vlay);
                    auto cfp = dev->create_program(gfx::Stage::Fragment, ccf.gxp.data(), ccf.gxp.size());
                    if (!cvp || !cfp) {
                        check(false, "legacy shadow caster program creation");
                        return;
                    }
                    dev->set_render_target(nullptr, smap.get());
                    dev->clear(false, z0, true, 0.0f, false, 0);
                    const float zs[4] = {0.75f, 0.25f, 0.60f, 0.40f};
                    for (int t = 0; t < 4; ++t) {
                        dev->set_viewport({(t & 1) * 32, (t >> 1) * 32, 32, 32});
                        CasterConst ccb{};
                        ccb.object_to_world = Matrix4::identity();
                        ccb.world_to_object = Matrix4::identity();
                        ccb.world_to_clip = Matrix4::identity();
                        ccb.light_pos = {0, 1, 0, 0};
                        ccb.light_fwd = {0, -1, 0, 0};
                        ccb.shadow_bias = {0.0f, 1.0f, 0.0f, 0.0f};
                        dev->set_constants(gfx::Stage::Vertex, 0, &ccb, sizeof ccb);
                        const float qv[6 * 6] = {
                            -1, -1, zs[t], 0, 1, 0,  1, -1, zs[t], 0, 1, 0,  -1, 1, zs[t], 0, 1, 0,
                             1, -1, zs[t], 0, 1, 0,  1,  1, zs[t], 0, 1, 0,  -1, 1, zs[t], 0, 1, 0,
                        };
                        auto qvb = dev->create_buffer(gfx::BufferKind::Vertex, sizeof qv, qv, gfx::BufferUsage::Static);
                        gfx::DrawCall cdc;
                        cdc.vs = cvp.get();
                        cdc.ps = cfp.get();
                        cdc.state.ztest = 7;
                        cdc.state.zwrite = true;
                        cdc.state.cull = 0;
                        cdc.state.blend.write_mask = 0;
                        cdc.state.offset_factor = -1.0f;
                        gfx::VertexAttrib ca[2] = {
                            {gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 3, 0, 0},
                            {gfx::Semantic::Normal, 0, gfx::AttribFormat::Float32, 3, 12, 0},
                        };
                        cdc.attribs = ca;
                        cdc.attrib_count = 2;
                        cdc.stream_count = 1;
                        cdc.streams[0] = {qvb.get(), 24, 0};
                        cdc.index_count = 6;
                        dev->draw(cdc);
                    }
                    gfx::Texture* csnap = dev->snapshot_depth(smap.get());
                    dev->set_render_target(nullptr, nullptr);
                    dev->set_viewport({0, 0, 64, 64});
                    dev->clear(true, z0, false, 0, false, 0);
                    dev->set_texture(gfx::Stage::Fragment, 0, csnap);
                    dev->set_sampler(gfx::Stage::Fragment, 0, pc);
                    gfx::DrawCall sc;
                    sc.vs = svp.get();
                    sc.ps = sfp_f32.get();
                    sc.state.ztest = 8;
                    sc.state.zwrite = false;
                    sc.state.cull = 0;
                    gfx::VertexAttrib sa{gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 2, 0, 0};
                    sc.attribs = &sa;
                    sc.attrib_count = sc.stream_count = 1;
                    sc.streams[0] = {tri_vb.get(), 8, 0};
                    sc.index_count = 3;
                    dev->draw(sc);
                    std::vector<uint8_t> px;
                    bool ok = false;
                    if (dev->read_pixels(nullptr, 0, 0, 64, 64, px) && px.size() == 64 * 64 * 4) {
                        ok = true;
                        for (int t = 0; t < 4; ++t) {
                            const int x = 16 + (t & 1) * 32, y = 16 + (t >> 1) * 32;
                            const auto* pixel = &px[(y * 64 + x) * 4];
                            const int expected = int(zs[t] * 255.0f + 0.5f);
                            RLOG("probe", "depth_shadow caster-4vp tile %d: expected (%d,%d), got (%d,%d)",
                                 t, expected, 255 - expected, pixel[0], pixel[1]);
                            if (!depth_matches(pixel, expected)) ok = false;
                        }
                    }
                    check(ok, "legacy shadow caster 4-viewport atlas writes");
                } else {
                    check(false, "legacy shadow caster shader compilation: " + ccv.log + " " + ccf.log);
                }
            }
        }
    }
    dev->set_render_target(nullptr, nullptr);
}

// Hardware paletted textures (P4_ABGR and P8_ABGR) on GXM:
// - NPOT odd-width P4_ABGR (15x7) with distinct odd/even pixels to prove nibble order (low=even x, high=odd x),
//   8-byte strided row layout, and hardware Point filter forcing even when Bilinear is requested;
// - NPOT odd-width P8_ABGR (17x9) linear strided;
// - POT swizzled P8_ABGR (16x16) covering all 256 palette entries, both 1:1 and 2x2 Wrap::Repeat.
void probe_paletted(gfx::Device* dev) {
    const char* vs_src =
        "void main(float2 position : POSITION, float2 uv : TEXCOORD0, out float4 o : POSITION, out float2 o_uv : TEXCOORD0) {\n"
        "    o = float4(position, 0.5, 1.0);\n"
        "    o_uv = uv;\n"
        "}\n";
    const char* fs_src =
        "uniform sampler2D _MainTex;\n"
        "float4 main(float2 uv : TEXCOORD0) : COLOR { return tex2D(_MainTex, uv); }\n";
    gfx::gxm::CompileResult v, f;
    if (!gfx::gxm::compile(gfx::Stage::Vertex, vs_src, {}, v) || !gfx::gxm::compile(gfx::Stage::Fragment, fs_src, {}, f)) {
        check(false, "paletted probe: programs don't compile: " + v.log + f.log);
        return;
    }
    gfx::ProgramLayout flayout;
    flayout.textures.push_back({"_MainTex", 0, 0});
    auto vs = dev->create_program(gfx::Stage::Vertex, v.gxp.data(), v.gxp.size());
    auto ps = dev->create_program(gfx::Stage::Fragment, f.gxp.data(), f.gxp.size(), &flayout);
    if (!vs || !ps) {
        check(false, "paletted probe: no programs");
        return;
    }
    int bb_w = 0, bb_h = 0;
    dev->backbuffer_size(bb_w, bb_h);
    struct Vertex {
        float x, y, u, v;
    };
    auto make_quad = [&](float reps) {
        const Vertex q[6] = {
            {-1, -1, 0, reps}, {1, -1, reps, reps}, {-1, 1, 0, 0},
            {1, -1, reps, reps}, {1, 1, reps, 0}, {-1, 1, 0, 0},
        };
        return dev->create_buffer(gfx::BufferKind::Vertex, sizeof q, q, gfx::BufferUsage::Static);
    };
    auto vb1 = make_quad(1.0f);
    auto vb2 = make_quad(2.0f);
    if (!vb1 || !vb2) {
        check(false, "paletted probe: no vertex buffers");
        return;
    }

    std::vector<std::string> bad;
    auto check_reject = [&](const char* what, gfx::Format fmt, int w, int h, int mips, bool render_target) {
        gfx::TextureDesc d;
        d.width = w;
        d.height = h;
        d.mips = mips;
        d.format = fmt;
        d.render_target = render_target;
        if (dev->texture_supported(d)) bad.push_back(std::string(what) + ": texture_supported returned true");
        if (dev->create_texture(d)) bad.push_back(std::string(what) + ": create_texture succeeded");
    };
    check_reject("P4 mips=2", gfx::Format::P4, 16, 16, 2, false);
    check_reject("P8 mips=2", gfx::Format::P8, 16, 16, 2, false);
    check_reject("P4 RT", gfx::Format::P4, 16, 16, 1, true);
    check_reject("P8 RT", gfx::Format::P8, 16, 16, 1, true);

    auto draw_and_verify = [&](const std::string& label, gfx::Texture* tex, int draw_w, int draw_h,
                               const gfx::Sampler& smp, gfx::Buffer* vb, int src_w, int src_h,
                               const std::vector<uint8_t>& want_rgba) {
        dev->set_render_target(nullptr, nullptr);
        dev->set_viewport({0, 0, bb_w, bb_h});
        const float clear_bg[4] = {0, 0, 0, 0};
        dev->clear(true, clear_bg, false, 0, false, 0);
        dev->set_viewport({0, 0, draw_w, draw_h});
        dev->set_texture(gfx::Stage::Fragment, 0, tex);
        dev->set_sampler(gfx::Stage::Fragment, 0, smp);
        gfx::DrawCall c;
        c.vs = vs.get();
        c.ps = ps.get();
        c.state.ztest = 0;
        c.state.zwrite = false;
        c.state.cull = 0;
        gfx::VertexAttrib a[2];
        a[0].semantic = gfx::Semantic::Position;
        a[0].format = gfx::AttribFormat::Float32;
        a[0].dim = 2;
        a[1].semantic = gfx::Semantic::TexCoord;
        a[1].format = gfx::AttribFormat::Float32;
        a[1].dim = 2;
        a[1].offset = 8;
        c.attribs = a;
        c.attrib_count = 2;
        c.streams[0] = {vb, uint32_t(sizeof(Vertex)), 0};
        c.stream_count = 1;
        c.index_count = 6;
        dev->draw(c);
        std::vector<uint8_t> px;
        if (!dev->read_pixels(nullptr, 0, 0, draw_w, draw_h, px)) {
            bad.push_back(label + ": read_pixels failed");
            return;
        }
        int wrong = 0;
        std::string first_diff;
        for (int y = 0; y < draw_h; y++) {
            for (int x = 0; x < draw_w; x++) {
                const uint8_t* got = &px[(size_t(y) * size_t(draw_w) + size_t(x)) * 4];
                const uint8_t* exp = &want_rgba[(size_t(y % src_h) * size_t(src_w) + size_t(x % src_w)) * 4];
                if (got[0] != exp[0] || got[1] != exp[1] || got[2] != exp[2] || got[3] != exp[3]) {
                    if (wrong == 0) {
                        char b[160];
                        std::snprintf(b, sizeof b, "(%d,%d) got %u,%u,%u,%u want %u,%u,%u,%u", x, y, got[0], got[1],
                                      got[2], got[3], exp[0], exp[1], exp[2], exp[3]);
                        first_diff = b;
                    }
                    wrong++;
                }
            }
        }
        if (wrong) bad.push_back(label + ": " + std::to_string(wrong) + " pixels off, first " + first_diff);
    };

    // 1. NPOT odd-width P4_ABGR (15x7): distinct even/odd pixels prove nibble order (low=even x, high=odd x).
    {
        const int w = 15, h = 7;
        const size_t row_bytes = gfx::row_pitch(gfx::Format::P4, w);
        std::vector<uint8_t> payload(64 + row_bytes * size_t(h), 0);
        for (int i = 0; i < 16; i++) {
            payload[size_t(i) * 4 + 0] = uint8_t(i * 17);
            payload[size_t(i) * 4 + 1] = uint8_t(255 - i * 15);
            payload[size_t(i) * 4 + 2] = uint8_t((i * 53 + 19) & 0xFF);
            payload[size_t(i) * 4 + 3] = uint8_t(i == 0 ? 0 : (120 + i * 9));
        }
        std::vector<uint8_t> want(size_t(w) * size_t(h) * 4);
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                // Even x uses indices 0..7, odd x uses indices 8..15 so swapped nibbles always fail every pixel.
                const uint8_t idx = uint8_t(((x & 1) ? 8 : 0) + ((x / 2 + y * 3) & 7));
                std::memcpy(&want[(size_t(y) * size_t(w) + size_t(x)) * 4], &payload[size_t(idx) * 4], 4);
                uint8_t& b = payload[64 + size_t(y) * row_bytes + size_t(x >> 1)];
                if (x & 1) b |= uint8_t(idx << 4);
                else b |= uint8_t(idx & 0x0Fu);
            }
        }
        gfx::TextureDesc d;
        d.width = w;
        d.height = h;
        d.format = gfx::Format::P4;
        auto tex = dev->create_texture(d, payload.data());
        if (!tex) {
            bad.push_back("P4 15x7: create_texture failed");
        } else {
            gfx::Sampler smp;
            smp.filter = gfx::Filter::Point;
            smp.wrap_u = smp.wrap_v = gfx::Wrap::Clamp;
            draw_and_verify("P4 15x7 Point", tex.get(), w, h, smp, vb1.get(), w, h, want);
            // Request Bilinear to prove GXM forces Point on paletted textures.
            smp.filter = gfx::Filter::Bilinear;
            draw_and_verify("P4 15x7 Bilinear->Point", tex.get(), w, h, smp, vb1.get(), w, h, want);
        }
    }

    // 2. NPOT odd-width P8_ABGR (17x9) linear strided.
    {
        const int w = 17, h = 9;
        std::vector<uint8_t> payload(1024 + size_t(w) * size_t(h), 0);
        for (int i = 0; i < 256; i++) {
            payload[size_t(i) * 4 + 0] = uint8_t(i);
            payload[size_t(i) * 4 + 1] = uint8_t((i * 5 + 37) & 0xFF);
            payload[size_t(i) * 4 + 2] = uint8_t(255 - i);
            payload[size_t(i) * 4 + 3] = uint8_t(i == 0 ? 0 : (128 | (i & 127)));
        }
        std::vector<uint8_t> want(size_t(w) * size_t(h) * 4);
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                const uint8_t idx = uint8_t((y * w + x * 7 + 3) & 0xFF);
                payload[1024 + size_t(y) * size_t(w) + size_t(x)] = idx;
                std::memcpy(&want[(size_t(y) * size_t(w) + size_t(x)) * 4], &payload[size_t(idx) * 4], 4);
            }
        }
        gfx::TextureDesc d;
        d.width = w;
        d.height = h;
        d.format = gfx::Format::P8;
        auto tex = dev->create_texture(d, payload.data());
        if (!tex) {
            bad.push_back("P8 17x9: create_texture failed");
        } else {
            gfx::Sampler smp;
            smp.filter = gfx::Filter::Point;
            smp.wrap_u = smp.wrap_v = gfx::Wrap::Clamp;
            draw_and_verify("P8 17x9 NPOT linear", tex.get(), w, h, smp, vb1.get(), w, h, want);
        }
    }

    // 3. POT swizzled P8_ABGR (16x16) covering all 256 palette entries, 1:1 and 2x2 Repeat.
    {
        const int w = 16, h = 16;
        std::vector<uint8_t> payload(1024 + size_t(w) * size_t(h), 0);
        for (int i = 0; i < 256; i++) {
            payload[size_t(i) * 4 + 0] = uint8_t((i * 3 + 11) & 0xFF);
            payload[size_t(i) * 4 + 1] = uint8_t((i * 7 + 29) & 0xFF);
            payload[size_t(i) * 4 + 2] = uint8_t((i * 13 + 71) & 0xFF);
            payload[size_t(i) * 4 + 3] = uint8_t(i == 0 ? 0 : 255);
        }
        std::vector<uint8_t> want(size_t(w) * size_t(h) * 4);
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                const uint8_t idx = uint8_t(y * 16 + x);
                payload[1024 + size_t(y) * size_t(w) + size_t(x)] = idx;
                std::memcpy(&want[(size_t(y) * size_t(w) + size_t(x)) * 4], &payload[size_t(idx) * 4], 4);
            }
        }
        gfx::TextureDesc d;
        d.width = w;
        d.height = h;
        d.format = gfx::Format::P8;
        auto tex = dev->create_texture(d, payload.data());
        if (!tex) {
            bad.push_back("P8 16x16: create_texture failed");
        } else {
            gfx::Sampler smp;
            smp.filter = gfx::Filter::Point;
            smp.wrap_u = smp.wrap_v = gfx::Wrap::Repeat;
            draw_and_verify("P8 16x16 POT swizzled 1:1", tex.get(), w, h, smp, vb1.get(), w, h, want);
            draw_and_verify("P8 16x16 POT swizzled 2x2 Repeat", tex.get(), w * 2, h * 2, smp, vb2.get(), w, h, want);
        }
    }

    dev->set_render_target(nullptr, nullptr);
    std::string list;
    for (const std::string& b : bad) list += "; " + b;
    check(bad.empty(), "paletted: NPOT P4_ABGR 15x7 (nibble order + Point forced), NPOT P8_ABGR 17x9, POT swizzled "
                       "P8_ABGR 16x16 (all 256 entries + 2x2 Repeat), invalid desc rejected" + list);
}

// Two read-backs of the presented frame with no draw between see the same image.
void probe_double_readback() {
    std::vector<uint8_t> a, b;
    const bool ok = read_back(nullptr, 0, 0, 960, 544, a) && read_back(nullptr, 0, 0, 960, 544, b);
    size_t differ = 0, lit = 0;
    if (ok && a.size() == b.size())
        for (size_t i = 0; i < a.size(); i += 4) {
            differ += std::memcmp(&a[i], &b[i], 3) != 0;
            lit += (a[i] | a[i + 1] | a[i + 2]) != 0;
        }
    check(ok && a.size() == b.size() && differ == 0 && lit > a.size() / 8,
          "two read-backs of the presented frame agree (" + std::to_string(differ) + " pixels differ, " +
              std::to_string(lit) + " not black)");
}

// Multi-touch phases and the simulated mouse, driven through the input module the panel feeds
// (Vita3K's headless mode has no touch input). Contact ids 1000+ can't clash with the panel's.
void probe_touch() {
    std::vector<std::string> bad;
    int frame = 0;
    auto latch = [&] { input::begin_frame(frame++, 1.0f / 60); };
    auto expect = [&](const char* step, int count, std::initializer_list<std::pair<int, input::TouchPhase>> phases) {
        if (input::touch_count() != count) {
            bad.push_back(std::string(step) + ": " + std::to_string(input::touch_count()) + " touches");
            return;
        }
        int i = 0;
        for (auto [id, phase] : phases) {
            input::Touch t;
            if (!input::get_touch(i++, t) || t.finger_id != id || t.phase != phase)
                bad.push_back(std::string(step) + ": touch " + std::to_string(i - 1) + " is finger " + std::to_string(t.finger_id) +
                              " phase " + std::to_string(int(t.phase)));
        }
    };
    auto mouse = [&](const char* step, bool held, bool down, bool up, float x, float y) {
        float mx, my;
        input::get_mouse_position(mx, my);
        if (input::get_mouse_button(0) != held || input::get_mouse_button_down(0) != down || input::get_mouse_button_up(0) != up ||
            mx != x || my != y)
            bad.push_back(std::string(step) + ": mouse 0 held " + std::to_string(input::get_mouse_button(0)) + " at " +
                          std::to_string(int(mx)) + "," + std::to_string(int(my)));
    };
    using P = input::TouchPhase;
    latch();
    input::touch_contact(1000, true, 100, 200);
    latch();
    expect("first finger", 1, {{0, P::Began}});
    mouse("first finger", true, true, false, 100, 200);
    input::touch_contact(1000, true, 100, 200);
    input::touch_contact(1001, true, 500, 300);
    latch();
    expect("second finger", 2, {{0, P::Stationary}, {1, P::Began}});
    mouse("second finger", true, false, false, 100, 200);
    input::touch_contact(1000, false, 100, 200);
    input::touch_contact(1001, true, 520, 310);
    latch();
    expect("first lifted", 2, {{0, P::Ended}, {1, P::Moved}});
    mouse("first lifted", false, false, true, 100, 200);  // no hand-off to the second finger
    input::Touch t;
    if (input::get_touch(1, t) && (t.dx != 20 || t.dy != 10)) bad.push_back("second finger's delta");
    latch();
    expect("second alone", 1, {{1, P::Stationary}});
    mouse("second alone", false, false, false, 100, 200);
    input::touch_contact(1001, false, 520, 310);
    latch();
    expect("second lifted", 1, {{1, P::Ended}});
    latch();
    expect("none", 0, {});
    input::touch_contact(1002, true, 10, 10);
    latch();
    expect("new gesture", 1, {{0, P::Began}});
    mouse("new gesture", true, true, false, 10, 10);
    input::touch_contact(1002, false, 10, 10);
    latch();
    expect("new gesture lifted", 1, {{0, P::Ended}});
    mouse("new gesture lifted", false, false, true, 10, 10);
    latch();
    std::string list;
    for (const std::string& b : bad) list += "; " + b;
    check(bad.empty() && input::touch_supported(), "multi-touch phases and the simulated mouse" + list);
}

// Texture substitution through GXM (render/texture_pack.h). The synthetic cases always run
// (player/probe_texture_pack.cpp: among them A, B, A, B in one scene under a one-page budget). A
// game's pack runs when one is requested: tools/vita-engine/emu.sh snapshots the held version (or
// "none") into the instance-private kTexturePackPinnedRequest before launch so concurrent staging
// cannot change what the probe reads. When no per-run pin is present (for example on a console via
// tools/vita-console/run.py), we fall back to the shared kTexturePackRequest. Then the pack must be
// there and be that manifest, or the step fails.
void probe_texture_pack() {
    player::texture_pack_synthetic(kOut + "/texture-pack-synthetic",
                                   "all", check,
                                   [](const std::string& line) { RLOG("probe", "%s", line.c_str()); });
    std::string req_source = kTexturePackRequest;
    bool pinned = false;
    std::string raw;
    if (std::FILE* f = std::fopen(kTexturePackPinnedRequest.c_str(), "rb")) {
        pinned = true;
        req_source = kTexturePackPinnedRequest;
        char buf[400] = {};
        const size_t n = std::fread(buf, 1, sizeof buf - 1, f);
        std::fclose(f);
        raw.assign(buf, n);
    } else if (std::FILE* f = std::fopen(kTexturePackRequest.c_str(), "rb")) {
        char buf[400] = {};
        const size_t n = std::fread(buf, 1, sizeof buf - 1, f);
        std::fclose(f);
        raw.assign(buf, n);
    }
    while (!raw.empty() && (raw.back() == '\n' || raw.back() == '\r' || raw.back() == ' ' || raw.back() == '\t'))
        raw.pop_back();
    const size_t first = raw.find_first_not_of(" \t\r\n");
    if (first != std::string::npos) raw.erase(0, first);
    if (raw.empty() || raw == "none") {
        RLOG("probe", "texture-pack: no pack requested (%s%s)", pinned ? "pinned: " : "", req_source.c_str());
        return;
    }
    std::string want = raw, manifest = kTexturePack + "/manifest.bin";
    // "<sha256> <manifest path>": a pack staged elsewhere in ux0:radical-data (a console has no copy at kTexturePack,
    // and tools/vita-engine/emu.sh pins the held versioned directory here).
    const size_t sp = want.find(' ');
    if (sp != std::string::npos) {
        const size_t pstart = want.find_first_not_of(" \t", sp);
        const std::string path = pstart == std::string::npos ? std::string() : want.substr(pstart);
        want.resize(sp);
        if (path.rfind("ux0:radical-data/", 0) != 0 || path.find("..") != std::string::npos) {
            check(false, "texture-pack: the request names " + path + ", not a file inside ux0:radical-data/");
            return;
        }
        manifest = path;
    }
    RLOG("probe", "texture-pack: %s request %s -> %s (manifest SHA-256 %s...)", pinned ? "pinned" : "shared",
         req_source.c_str(), manifest.c_str(), want.substr(0, 16).c_str());
    std::vector<uint8_t> bytes;
    std::string why;
    const bool present = texture_pack::read_whole_file(manifest, size_t(64) << 20, bytes, why);
    uint8_t digest[32] = {};
    if (present) sha256(bytes.data(), bytes.size(), digest);
    if (!present || hex(digest, 32) != want) {
        check(false, "texture-pack: the requested pack (manifest SHA-256 " + want.substr(0, 16) + "...) is at " + manifest +
                         (present ? ", but that manifest is another (" + hex(digest, 32).substr(0, 16) + "...)" : ": " + why));
        return;
    }
    if (!texture_pack::open(manifest, texture_pack::kNoBudget)) {
        check(false, "texture-pack: the manifest opens");
        return;
    }
    log_memory("texture-pack: before");
    const double t0 = platform::now();
    std::vector<texture_pack::CheckResult> results = texture_pack::check_draws(1, 1024, "");
    int passed = 0, variants = 0;
    for (const texture_pack::CheckResult& r : results) {
        const bool ok = !r.failed && r.pixels_drawn > 0 && r.pixels_differing == 0 && r.draws > 0 && r.redirected == r.draws;
        passed += ok;
        variants += r.variant != "-";
        char line[360];
        std::snprintf(line, sizeof line,
                      "texture-pack: source %d %s, %d frames (%d tiled), %d draws, %d to pages, %lld pixels drawn, %lld differ "
                      "(max %d)%s%s",
                      r.source, r.variant.c_str(), r.frames, r.tiles, r.draws, r.redirected, r.pixels_drawn, r.pixels_differing,
                      r.max_channel_difference, r.failed ? " -- " : "", r.why.c_str());
        check(ok, line);
    }
    check(variants >= 16 && passed == int(results.size()),
          "texture-pack: source 0 passed " + std::to_string(passed) + " of " + std::to_string(results.size()) + " variants");
    RLOG("probe", "texture-pack: checked in %.1f s", platform::now() - t0);
    texture_pack::log_run_end();
    texture_pack::close();
    log_memory("texture-pack: after");
}

// The atlas page: kAtlas x kAtlas RGBA8, rows bottom first, cells of 128x128 each with its own hue, a gradient
// and a grid, so every sprite and the RGBA4444 crop have distinct texels. Opaque, as the scene draws without blending.
Texture2D* make_atlas() {
    auto* t = new Texture2D();
    t->width = t->height = kAtlas;
    t->pixel_format = gfx::Format::RGBA8;
    t->pixels.resize(size_t(kAtlas) * kAtlas * 4);
    for (int y = 0; y < kAtlas; y++)
        for (int x = 0; x < kAtlas; x++) {
            uint8_t* p = &t->pixels[(size_t(y) * kAtlas + x) * 4];
            const int cell = (y / 128) * 8 + x / 128, cx = x % 128, cy = y % 128;
            const bool line = cx < 2 || cy < 2 || ((cx / 16 + cy / 16) & 1);
            p[0] = uint8_t((cell * 37 + cx) & 0xff);
            p[1] = uint8_t((cell * 91 + cy * 2) & 0xff);
            p[2] = uint8_t(line ? 255 - cell * 3 : cell * 4);
            p[3] = 255;
        }
    t->filter = 0;  // point-filtered, as 2D pages usually are
    t->dirty = true;
    return t;
}

// An exception nothing caught: say what it was before the abort.
void on_terminate() {
    log_enter_emergency();  // no lock another thread may hold (core/log.h)
    std::exception_ptr e = std::current_exception();
    try {
        if (e) std::rethrow_exception(e);
        RERROR("host", "std::terminate without an exception");
    } catch (const std::exception& x) {
        RERROR("host", "uncaught exception: %s", x.what());
    } catch (...) {
        RERROR("host", "uncaught exception of an unknown type");
    }
    log_close();
    std::abort();
}

// Batch AOT shader pre-compiler mode: when ux0:data/radical-engine/compile-jobs.bin is present
// (staged by tools/recovered/precompile_shaders.py via vita_emu.sh --probes --cg-jobs), compile
// every listed Cg job with SceShaccCg into ux0:data/radical-engine/shader-cache/<key>.gxp and exit.
bool run_cg_jobs_batch(const std::string& jobs_path) {
    SceIoStat st;
    if (sceIoGetstat(jobs_path.c_str(), &st) < 0) return false;
    const double t0 = platform::now();
    RLOG("host", "cg-jobs batch mode: reading %s (%lld bytes)", jobs_path.c_str(), (long long)st.st_size);
    std::vector<uint8_t> raw;
    {
        std::FILE* f = std::fopen(jobs_path.c_str(), "rb");
        if (!f) {
            RERROR("host", "cg-jobs: cannot open %s", jobs_path.c_str());
            RLOG("host", "RESULT FAIL");
            return true;
        }
        std::fseek(f, 0, SEEK_END);
        long sz = std::ftell(f);
        std::fseek(f, 0, SEEK_SET);
        if (sz > 0) {
            raw.resize(size_t(sz));
            if (std::fread(raw.data(), 1, size_t(sz), f) != size_t(sz)) raw.clear();
        }
        std::fclose(f);
    }
    std::vector<gfx::gxm::CgCompileJob> jobs;
    std::string why;
    if (!gfx::gxm::decode_cg_jobs(raw.data(), raw.size(), jobs, why)) {
        RERROR("host", "cg-jobs: invalid bundle %s: %s", jobs_path.c_str(), why.c_str());
        RLOG("host", "RESULT FAIL");
        return true;
    }
    if (!gfx::gxm::compiler_available(&why)) {
        RERROR("host", "cg-jobs: SceShaccCg unavailable: %s", why.c_str());
        RLOG("host", "RESULT FAIL");
        return true;
    }
    size_t compiled = 0, cached = 0, failed = 0;
    for (size_t i = 0; i < jobs.size(); i++) {
        const gfx::gxm::CgCompileJob& j = jobs[i];
        const uint64_t key = gfx::gxm::cache_key(j.stage, j.source, j.defines);
        if (key != j.key) {
            RERROR("host", "cg-jobs [%u/%u] %s: key mismatch (job %016llx vs runtime %016llx)", unsigned(i + 1),
                   unsigned(jobs.size()), j.label.c_str(), (unsigned long long)j.key, (unsigned long long)key);
            failed++;
            continue;
        }
        gfx::gxm::CompileResult r;
        if (!gfx::gxm::compile(j.stage, j.source, j.defines, r)) {
            RERROR("host", "cg-jobs [%u/%u] %016llx %s: compile failed: %s", unsigned(i + 1), unsigned(jobs.size()),
                   (unsigned long long)key, j.label.c_str(), r.log.c_str());
            failed++;
            continue;
        }
        if (r.from_cache) cached++;
        else compiled++;
        if ((i + 1) % 50 == 0 || i + 1 == jobs.size())
            RLOG("host", "cg-jobs: %u/%u done (%u compiled, %u cached, %u failed, %.1f s)", unsigned(i + 1),
                 unsigned(jobs.size()), unsigned(compiled), unsigned(cached), unsigned(failed), platform::now() - t0);
    }
    RLOG("host", "cg-jobs finished in %.1f s: %u total (%u compiled, %u cached, %u failed)", platform::now() - t0,
         unsigned(jobs.size()), unsigned(compiled), unsigned(cached), unsigned(failed));
    RLOG("host", "RESULT %s", failed == 0 ? "PASS" : "FAIL");
    return true;
}

}  // namespace

// core/det_math.h on the Vita's CPU: the digest of its results must be the PC's and Linux's (tests/core/det_math_test.cpp),
// or the console plays a route differently from the gate. Also logs what a call costs against newlib's.
static uint32_t read_fpscr() {
    uint32_t v;
    asm volatile("vmrs %0, fpscr" : "=r"(v));
    return v;
}

static void write_fpscr(uint32_t v) { asm volatile("vmsr fpscr, %0" : : "r"(v)); }

static void probe_det_math() {
    const uint32_t fpscr = read_fpscr();
    const double t0 = platform::now();
    uint64_t parts[detmath::digest::kParts];
    const uint64_t d = detmath::digest::compute(parts);
    const double digest_ms = (platform::now() - t0) * 1000;
    std::string per;
    for (int i = 0; i < detmath::digest::kParts; ++i) {
        char b[48];
        std::snprintf(b, sizeof b, " %s %016llx", detmath::digest::kPartNames[i], (unsigned long long)parts[i]);
        per += b;
    }
    // FPSCR: FZ (bit 24) flushes subnormals to zero, DN (bit 25) gives the default NaN; a console starts threads with
    // both on, where a PC is IEEE. With both off the digest must be the PC's: the same arithmetic. With them on it
    // differs where a result passes through a subnormal (exp, log, pow, atan2), as any float arithmetic does.
    write_fpscr(fpscr & ~((1u << 24) | (1u << 25)));
    const uint64_t d_ieee = detmath::digest::compute();
    write_fpscr(fpscr);
    char hex[17];
    std::snprintf(hex, sizeof hex, "%016llx", (unsigned long long)d_ieee);
    check(d_ieee == detmath::digest::kGolden,
          std::string("det_math digest with FZ and DN off 0x") + hex + " (PC and Linux: 0x60f990f8a11247f0)");
    RLOG("host", "det_math: FPSCR 0x%08x (FZ %u, DN %u); digest in this mode 0x%016llx, per function:%s",
         (unsigned)fpscr, (unsigned)((fpscr >> 24) & 1), (unsigned)((fpscr >> 25) & 1), (unsigned long long)d,
         per.c_str());
    const int n = 200000;
    volatile float sink = 0;
    auto time_ns = [&](auto f) {
        float acc = 0;
        const double a = platform::now();
        for (int i = 0; i < n; ++i) acc += f(float(i) * 1e-4f - 10.0f);
        sink = acc;
        return (platform::now() - a) * 1e9 / n;
    };
    const double det_sc = time_ns([](float x) { float s, c; detmath::sincos(x, s, c); return s + c; });
    const double lib_sc = time_ns([](float x) { return sinf(x) + cosf(x); });
    const double det_s = time_ns([](float x) { return detmath::sin(x); });
    const double lib_s = time_ns([](float x) { return sinf(x); });
    const double det_a = time_ns([](float x) { return detmath::atan2(x, 0.7f); });
    const double lib_a = time_ns([](float x) { return atan2f(x, 0.7f); });
    const double det_p = time_ns([](float x) { return detmath::pow(std::fabs(x) * 0.3f, 2.4f); });
    const double lib_p = time_ns([](float x) { return powf(std::fabs(x) * 0.3f, 2.4f); });
    (void)sink;
    RLOG("host",
         "det_math: digest in %.1f ms; ns a call, det_math / newlib: sincos %.0f / %.0f (sinf+cosf), sin %.0f / %.0f, "
         "atan2 %.0f / %.0f, pow %.0f / %.0f",
         digest_ms, det_sc, lib_sc, det_s, lib_s, det_a, lib_a, det_p, lib_p);
}

int main() {
    platform::note_thread(sceKernelGetThreadId());
    std::set_terminate(on_terminate);
    platform::make_dir("ux0:data");
    platform::make_dir(kOut);
    log_open((kOut + "/log.txt").c_str());
    const double t_start = platform::now();
    RLOG("host", "radical_vita: engine probes (process age %.0f ms)", platform::process_age_ms());
    // Checks the log's format rewrite for newlib (core/log.cpp): "-5 12345678901 7 ok".
    RLOG("host", "printf check: %lld %llu %zu %s", (long long)-5, 12345678901ull, size_t(7), "ok");
    log_memory("start");
    gfx::gxm::set_cache_dir(kOut + "/shader-cache");
    {
        SceIoStat st{};
        if (sceIoGetstat("app0:shader-cache.bin", &st) >= 0)
            gfx::gxm::set_precompiled_cache_dir("app0:shader-cache.bin");
    }
    if (run_cg_jobs_batch(kOut + "/compile-jobs.bin")) {
        log_close();
        sceKernelExitProcess(0);
        return 0;
    }

    // The player's screen is the Vita's; the device comes up on first use.
    player::state.screen_width = 960;
    player::state.screen_height = 544;
    player::state.vsync_count = 1;
    // The probes run the device with lazy clears (RADICAL_GXM_LAZY_CLEARS, off by default in games): every probe's
    // expected pixels are those of the device drawing each clear, so they check that the lazy path keeps them.
    setenv("RADICAL_GXM_LAZY_CLEARS", "1", 1);
    auto fail_exit = [&]() -> int {
        RLOG("host", "RESULT FAIL");
        log_close();
        sceKernelExitProcess(1);
        return 1;
    };
    double t0 = platform::now();
    gfx::Device* dev = device();
    check(dev != nullptr, "GXM device");
    if (!dev) return fail_exit();
    RLOG("host", "GXM device up in %.1f ms", (platform::now() - t0) * 1000);
    probe_first_scene_fence(dev);  // first: it needs the device's first scene
    log_memory("device");
    probe_det_math();
#ifdef RADICAL_VITA_GPU_BENCH
    {
        // The GXM fill benchmark instead of the probes (hosts/vita/gpu_bench.cpp).
        const bool ok = vita_bench::run_gpu_bench(dev);
        RLOG("host", "RESULT %s", ok ? "PASS" : "FAIL");
        log_close();
        sceKernelExitProcess(0);
        return 0;
    }
#endif
#ifdef RADICAL_VITA_SUBMIT_BENCH
    {
        // The GXM submission benchmark instead of the probes (hosts/vita/submit_bench.cpp).
        const bool ok = vita_bench::run_submit_bench(dev);
        RLOG("host", "RESULT %s", ok ? "PASS" : "FAIL");
        log_close();
        sceKernelExitProcess(0);
        return 0;
    }
#endif
    probe_shader_cache(dev);
    probe_line_strip32(dev);
    probe_stencil(dev);
    probe_depth_shadow(dev);
    probe_paletted(dev);
    probe_builtin_cg(dev);
    probe_shader_parity(dev);
    load_game_cg();
    input::init();
    probe_touch();

    if (!*kData) {
        RLOG("host", "no game data named (tools/vita-engine/build.sh --data): device probes only");
        log_memory("end");
        RLOG("host", "done in %.1f s: %d passed, %d failed", platform::now() - t_start, g_pass, g_fail);
        RLOG("host", "RESULT %s", g_fail == 0 ? "PASS" : "FAIL");
        log_close();
        sceKernelExitProcess(0);
        return 0;
    }

    // --- load ---
    const std::string data = kData;
    check(data.rfind("ux0:radical-data/", 0) == 0 && data.find("..") == std::string::npos,
          "the data folder " + data + " is inside ux0:radical-data/");
    t0 = platform::now();
    bool opened = assets::open(kData, kSchemas);
    double load_ms = (platform::now() - t0) * 1000;
    check(opened, std::string("asset database on ") + kData);
    if (!opened) return fail_exit();
    RLOG("host", "asset database opened in %.1f ms", load_ms);
    log_memory("assets open");

    // --- shaders ---
    Scene s;
    t0 = platform::now();
    s.sprite = material("Hidden/BlitCopy");
    s.blit = material("Hidden/BlitCopy");
    double shader_ms = (platform::now() - t0) * 1000;
    check(s.sprite && s.blit, "Hidden/BlitCopy loads from the built-in resources");
    if (!s.sprite || !s.blit) return fail_exit();
    {
        const ShaderData& sd = *s.sprite->shader->data;
        const SubShader* sub = sd.active();
        const ProgramVariant* vs = (sub && !sub->passes.empty()) ? select_variant(sd, sub->passes[0].vs, {}) : nullptr;
        const ProgramVariant* ps = (sub && !sub->passes.empty()) ? select_variant(sd, sub->passes[0].ps, {}) : nullptr;
        bool programs = vs && vs->program && ps && ps->program;
        check(programs, "Hidden/BlitCopy: GXP programs for pass 0");
    }
    RLOG("host", "shaders and materials in %.1f ms", shader_ms);
    probe_texture_pack();

    // --- atlas ---
    t0 = platform::now();
    s.atlas = make_atlas();
    // The page's bottom-left corner (rows bottom first), for the RGBA4444 probe.
    std::vector<uint8_t> crop(size_t(kCrop) * kCrop * 4);
    for (int y = 0; y < kCrop; y++)
        std::memcpy(&crop[size_t(y) * kCrop * 4], &s.atlas->pixels[size_t(y) * size_t(s.atlas->width) * 4], size_t(kCrop) * 4);
    bool uploaded = s.atlas->gpu() != nullptr;
    double upload_ms = (platform::now() - t0) * 1000;
    s.atlas->apply(false, true);  // the CPU copy goes, as markNonReadable
    check(uploaded, "atlas page " + std::to_string(kAtlas) + "x" + std::to_string(kAtlas) + " on the GPU");
    RLOG("host", "atlas page made and uploaded in %.1f ms", upload_ms);
    log_memory("atlas uploaded");

    // --- scene objects ---
    const int32_t main_tex = property_id("_MainTex");
    s.sprite->props.set_texture(main_tex, s.atlas);
    s.atlas_block.props.set_texture(main_tex, s.atlas);
    // 64 sprite meshes, each a 128x128-pixel cell of the page (page v runs up).
    for (int i = 0; i < 64; i++) {
        int cx = i % 8, cy = i / 8;
        float u0 = float(cx * 128) / kAtlas, u1 = float(cx * 128 + 128) / kAtlas;
        float v1 = 1 - float(cy * 128) / kAtlas, v0 = 1 - float(cy * 128 + 128) / kAtlas;
        s.sprites.push_back(quad(10, 10, u0, v0, u1, v1));
    }
    s.target = new RenderTexture();
    s.target->name = "probe target";
    s.target->width = kTargetW;
    s.target->height = kTargetH;
    s.target->filter = 0;
    check(s.target->create(), "RenderTexture " + std::to_string(kTargetW) + "x" + std::to_string(kTargetH));
    s.render_cam = camera("Render Camera", -1, s.target, 2, {0.22f, 0.22f, 0.24f, 1});
    s.main_cam = camera("Main Camera", 0, nullptr, 2, {0, 0, 0, 1});

    // --- frame 0: the scene, read back ---
    const RenderCounters rc0 = render_counters();
    const uint64_t draws0 = gfx::counters().draws;
    draw_frame(s, 0);
    const RenderCounters rc1 = render_counters();
    RLOG("probe", "frame 0: %llu DrawMesh queued, %llu device draws, %llu batches merging %llu items",
         (unsigned long long)(rc1.draw_mesh - rc0.draw_mesh), (unsigned long long)(gfx::counters().draws - draws0),
         (unsigned long long)(rc1.batches - rc0.batches), (unsigned long long)(rc1.batched_draws - rc0.batched_draws));
    // Whether draws may merge depends on the shader's vertex program (render/dxbc_scan.h): checked when it allows it.
    bool may_batch = false;
    if (const SubShader* sub = s.sprite->shader->data->active()) {
        if (!sub->passes.empty()) {
            if (const ProgramVariant* vs = select_variant(*s.sprite->shader->data, sub->passes[0].vs, {}))
                may_batch = vs->canonical_object_transform;
        }
    }
    if (may_batch) check(rc1.batches > rc0.batches, "DrawMesh items batched");
    else RLOG("probe", "frame 0: Hidden/BlitCopy's vertex program doesn't allow batching here; not checked");
    std::vector<uint8_t> cam_px;
    save_png("frame0-target", s.target, kTargetW, kTargetH, &cam_px);
    save_png("frame0-screen", nullptr, 960, 544);
    probe_double_readback();

    // --- BlitCopy into a second target, texel for texel ---
    {
        auto* copy = new RenderTexture();
        copy->width = kTargetW;
        copy->height = kTargetH;
        copy->filter = 0;
        copy->create();
        blit(s.target, copy, nullptr, 0);
        std::vector<uint8_t> px;
        bool ok = save_png("blitcopy", copy, kTargetW, kTargetH, &px);
        size_t diff = 0;
        if (ok && px.size() == cam_px.size())
            for (size_t i = 0; i < px.size(); i++) diff += px[i] != cam_px[i];
        check(ok && px.size() == cam_px.size() && diff == 0,
              "Graphics.Blit with Hidden/BlitCopy copies the target exactly (" + std::to_string(diff) + " bytes differ)");
    }

    // --- formats ---
    probe_rgba4444(s, crop);
    probe_bc1(s);
    log_memory("probes done");

    // --- audio ---
    try {
        probe_audio();
    } catch (const std::exception& x) {
        check(false, std::string("audio probe threw: ") + x.what());
    }

    // --- frames ---
    std::vector<double> work, total, waits;
    double last = platform::now();
    gfx::gxm::take_gpu_wait_seconds();
    uint64_t draws_before = gfx::counters().draws, batches_before = render_counters().batches;
    uint32_t last_buttons = 0;
    for (int f = 1; f < kFrames + 1; f++) {
        double fs = platform::now();
        player::state.unscaled_delta_time = float(fs - last);
        input::begin_frame(f, player::state.unscaled_delta_time);
        uint32_t buttons = 0;
        for (int b = 0; b < 12; b++) buttons |= uint32_t(input::get_key(input::key::Joystick1Button0 + b)) << b;
        if (buttons != last_buttons) RLOG("input", "frame %d: joystick 1 buttons 0x%03x", f, unsigned(buttons));
        last_buttons = buttons;
        draw_frame(s, f);
        double fe = platform::now();
        double wait = gfx::gxm::take_gpu_wait_seconds();
        work.push_back((fe - fs - wait) * 1000);
        waits.push_back(wait * 1000);
        total.push_back((fe - last) * 1000);
        last = fe;
        if (f == kFrames / 2) log_memory("mid-run");
    }
    double draws_per_frame = double(gfx::counters().draws - draws_before) / kFrames;
    double batches_per_frame = double(render_counters().batches - batches_before) / kFrames;
    RLOG("frames",
         "%d frames of %d sprites: CPU work p50 %.2f / p90 %.2f / p99 %.2f / max %.2f ms; waits for the "
         "GPU and display p50 %.2f ms; frame interval p50 %.2f / p99 %.2f ms (%.1f fps); %.1f device draws and %.1f "
         "batches per frame",
         kFrames, kSprites, percentile(work, 0.5), percentile(work, 0.9), percentile(work, 0.99), percentile(work, 1.0),
         percentile(waits, 0.5), percentile(total, 0.5), percentile(total, 0.99), 1000.0 / std::max(0.001, percentile(total, 0.5)),
         draws_per_frame, batches_per_frame);
    // Keep the scene on the display a while, for the emulator's screenshots.
    for (int f = kFrames + 1; platform::now() - t_start < kHoldSeconds; f++) draw_frame(s, f);
    save_png("final-target", s.target, kTargetW, kTargetH);
    save_png("final-screen", nullptr, 960, 544);
    log_memory("end");
    gfx::gxm::MemoryStats g = gfx::gxm::memory_stats();
    RLOG("gxm", "%zu vertex and %zu fragment program variants, %zu scenes, %zu draws; %zu stencil state calls, %zu "
         "scenes keeping depth and stencil (%zu loading), %zu dropping it, %zu draws testing what was dropped",
         g.vertex_programs, g.fragment_programs, g.scenes, g.draws, g.stencil_state_calls, g.kept_scenes,
         g.loaded_scenes, g.dropped_scenes, g.lost_tests);
    audio::shutdown();
    RLOG("host", "done in %.1f s: %d passed, %d failed", platform::now() - t_start, g_pass, g_fail);
    RLOG("host", "RESULT %s", g_fail == 0 ? "PASS" : "FAIL");
    log_close();
    sceKernelExitProcess(0);
    return 0;
}

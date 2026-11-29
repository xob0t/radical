// radical_vita: Radical's engine on the PS Vita, with engine-only probes through the GXM backend.
//
// No managed code runs here: the probes drive the engine's own C++ API, as the game's icalls
// would. They read T2D's data with our loader from ux0 and check, in order:
//
//   load      the asset database on the game's _Data folder (globalgamemanagers and its files)
//   shaders   Unlit/NormalShader, ColorTransformShader, CRTShader and Hidden/BlitCopy, each pass
//             compiled from its Cg port to GXP (SceShaccCg) and bound by the game's reflection
//   atlas     the TextAsset texturepack/texturepack0 decoded with Texture2D::load_image
//   scene     a T2D-like frame: sprites of the atlas page as quad meshes queued with
//             Graphics.DrawMesh semantics (batched) and ColorTransform fills, rendered by a
//             camera into a 398x224 render texture, then blitted to the 960x544 screen by the
//             main camera's image effect with NormalShader, as UnityMain.OnRenderImage does
//   blitcopy  Graphics.Blit without a material into a second 398x224 target, compared texel
//             for texel with the source
//   crt       CRTShader over the screen
//   formats   RGBA4444 and a BC1 texture (swizzled) drawn and read back against expected texels
//   frames    N frames of the scene, timed (CPU work, GPU waits), with memory per heap
//   input     the pad and touch panel, read every frame (logged when they change)
//   audio     a few of the game's clips through the mixer and sceAudioOut
//
// Output: ux0:data/radical-engine/log.txt and PNGs of read-back frames in the same folder.
// Exits when done (the emulator's quit path, see the vita3k-debug skill, may crash after that).
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>

#include <algorithm>
#include <cmath>
#include <exception>
#include <cstdio>
#include <cstring>
#include <malloc.h>
#include <string>
#include <vector>

#include "assets/asset_objects.h"
#include "assets/assets.h"
#include "audio/audio.h"
#include "core/log.h"
#include "core/platform.h"
#include "gfx/gxm/gxm.h"
#include "input/input.h"
#include "player/player.h"
#include "render/image.h"
#include "render/material.h"
#include "render/objects.h"
#include "render/renderer.h"

using namespace radical;
using namespace radical::render;

// The C heap: most of the application's 256 MiB budget; GXM's LPDDR heap and the kernel
// objects take what's left. A 4096x4096 atlas being decoded needs about 128 MiB here.
extern "C" {
unsigned int _newlib_heap_size_user = 192 * 1024 * 1024;
unsigned int sceUserMainThreadStackSize = 1024 * 1024;

// Every thread gets a usable stack: vitasdk's pthreads default to a few KiB, and std::thread
// (the audio output and the mixer's streamer) runs on them.
SceUID __real_sceKernelCreateThread(const char* name, SceKernelThreadEntry entry, int priority, SceSize stack,
                                    SceUInt attr, int affinity, const SceKernelThreadOptParam* option);
SceUID __wrap_sceKernelCreateThread(const char* name, SceKernelThreadEntry entry, int priority, SceSize stack,
                                    SceUInt attr, int affinity, const SceKernelThreadOptParam* option) {
    if (stack < 256 * 1024) stack = 256 * 1024;
    return __real_sceKernelCreateThread(name, entry, priority, stack, attr, affinity, option);
}
}

namespace {

const char* const kData = "ux0:radical-data/t2d/Data";
const char* const kSchemas = "ux0:radical-data/typetrees";
const std::string kOut = "ux0:data/radical-engine";
constexpr int kFrames = 600;
constexpr int kSprites = 240;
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
    fm.size = sizeof fm;
    sceKernelGetFreeMemorySize(&fm);
    struct mallinfo mi = mallinfo();
    gfx::gxm::MemoryStats g = gfx::gxm::memory_stats();
    RLOG("mem",
         "%s: C heap %.1f MiB used of %.1f MiB taken (of %u MiB); GXM CDRAM %.1f MiB used (peak %.1f) in %.1f MiB of "
         "blocks, LPDDR %.1f MiB used (peak %.1f) in %.1f MiB, fixed %.1f MiB; kernel free: user %.1f MiB, CDRAM %.1f MiB, "
         "phycont %.1f MiB",
         when, mib(mi.uordblks), mib(mi.arena), _newlib_heap_size_user >> 20, mib(g.cdram.used), mib(g.cdram.peak),
         mib(g.cdram.reserved), mib(g.lpddr.used), mib(g.lpddr.peak), mib(g.lpddr.reserved), mib(g.fixed),
         mib(fm.size_user), mib(fm.size_cdram), mib(fm.size_phycont));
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
    // T2D's corner order: right-top, right-bottom, left-top, left-bottom; triangles 0 1 2, 2 1 3.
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
    cam->orthographic_size = 112;
    cam->clear_flags = clear;
    cam->background = bg;
    cam->target_texture = target;
    go->add_component(cam);
    return cam;
}

struct Scene {
    Texture2D* atlas = nullptr;
    Material* normal = nullptr;
    Material* ct = nullptr;
    Material* crt = nullptr;
    RenderTexture* cam_rt = nullptr;
    Camera* render_cam = nullptr;
    Camera* main_cam = nullptr;
    std::vector<Mesh*> sprites;
    Mesh* fill = nullptr;
    MaterialPropertyBlock atlas_block, red, green;
    int crt_mode = 0;  // 0: NormalShader blit to the screen; 1: CRTShader; 2: CRTShader fast
};

void queue_scene(Scene& s, int frame) {
    // Sprites on a grid that drifts, nearer ones later in the list, as T2D's depth-sorted layers.
    const int cols = 20;
    for (int i = 0; i < kSprites; i++) {
        int c = i % cols, r = i / cols;
        float x = -199 + 10 + float(c) * 20 + float((frame + i * 7) % 40) * 0.5f;
        float y = 112 - 10 - float(r) * 18;
        float z = 50 - float(i) * 0.1f;
        queue_mesh(s.sprites[size_t(i) % s.sprites.size()], 0, at(x, y, z), s.normal, 0, s.render_cam, &s.atlas_block);
    }
    // Two ColorTransform fills (fillRect): red called first but nearer, green second but farther.
    queue_mesh(s.fill, 0, at(-60, -70, 2), s.ct, 0, s.render_cam, &s.red);
    queue_mesh(s.fill, 0, at(-40, -80, 20), s.ct, 0, s.render_cam, &s.green);
}

CameraHooks hooks(Scene& s) {
    CameraHooks h;
    h.image_effect_count = [&s](Camera* c) { return c == s.main_cam ? 1 : 0; };
    h.image_effect = [&s](Camera*, int, RenderTexture*, RenderTexture* dst) {
        if (s.crt_mode == 0) {
            blit(s.cam_rt, dst, s.normal, 0);
        } else {
            s.crt->keywords.clear();
            if (s.crt_mode == 2) s.crt->keywords.push_back("T2D_CRT_FAST");
            blit(s.cam_rt, dst, s.crt, 0);
        }
    };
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
    // A handful of the game's clips: the first PCM and Vorbis ones the data lists.
    serialize::AssetDatabase& db = assets::db();
    std::vector<AudioClip*> clips;
    for (serialize::SerializedFile* f : db.files())
        for (const serialize::ObjectInfo& info : f->objects())
            if (info.class_id == 83 && clips.size() < 4)
                if (auto* c = dynamic_cast<AudioClip*>(assets::load({f, &info}))) clips.push_back(c);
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
    check(played > 0, "played " + std::to_string(played) + " of the game's clips through the mixer");
}

// An exception nothing caught: say what it was before the abort.
void on_terminate() {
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

}  // namespace

int main() {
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

    // The player's screen is the Vita's; the device comes up on first use.
    player::state.screen_width = 960;
    player::state.screen_height = 544;
    player::state.vsync_count = 1;
    double t0 = platform::now();
    gfx::Device* dev = device();
    check(dev != nullptr, "GXM device");
    if (!dev) return 1;
    RLOG("host", "GXM device up in %.1f ms", (platform::now() - t0) * 1000);
    log_memory("device");

    // --- load ---
    t0 = platform::now();
    bool opened = assets::open(kData, kSchemas);
    double load_ms = (platform::now() - t0) * 1000;
    check(opened, std::string("asset database on ") + kData);
    if (!opened) return 1;
    RLOG("host", "asset database opened in %.1f ms", load_ms);
    log_memory("assets open");
    input::init();

    // --- shaders ---
    Scene s;
    t0 = platform::now();
    s.normal = material("Unlit/NormalShader");
    s.ct = material("Unlit/ColorTransformShader");
    s.crt = material("Unlit/CRTShader");
    Material* blit_mat = material("Hidden/BlitCopy");
    double shader_ms = (platform::now() - t0) * 1000;
    check(s.normal && s.ct && s.crt && blit_mat, "the game's three shaders and Hidden/BlitCopy load");
    if (!s.normal || !s.ct || !s.crt) return 1;
    for (Material* m : {s.normal, s.ct, s.crt, blit_mat}) {
        const SubShader* sub = m ? m->shader->data->active() : nullptr;
        bool programs = sub && !sub->passes.empty() && !sub->passes[0].vs.empty() && sub->passes[0].vs.variants[0].program &&
                        !sub->passes[0].ps.empty() && sub->passes[0].ps.variants[0].program;
        check(programs, std::string(m ? m->name : "?") + ": GXP programs for pass 0");
    }
    RLOG("host", "shaders and materials in %.1f ms", shader_ms);

    // --- atlas ---
    serialize::AssetDatabase& db = assets::db();
    const serialize::unity::TextAsset* page = nullptr;
    t0 = platform::now();
    for (serialize::ObjectHandle h : db.find_resources("texturepack/texturepack0"))
        if ((page = db.get<serialize::unity::TextAsset>(h))) break;
    double read_ms = (platform::now() - t0) * 1000;
    check(page != nullptr, "TextAsset texturepack/texturepack0 from the Resources container");
    if (!page) return 1;
    RLOG("host", "atlas page PNG: %zu bytes read in %.1f ms", page->bytes.size(), read_ms);
    s.atlas = new Texture2D();
    s.atlas->filter = 0;  // the game point-filters its pages
    t0 = platform::now();
    bool loaded = s.atlas->load_image(reinterpret_cast<const uint8_t*>(page->bytes.data()), page->bytes.size(), false);
    double decode_ms = (platform::now() - t0) * 1000;
    check(loaded, "Texture2D.LoadImage of the page: " + std::to_string(s.atlas->width) + "x" + std::to_string(s.atlas->height));
    if (!loaded) return 1;
    log_memory("atlas decoded");
    // The page's bottom-left corner (rows bottom first), for the RGBA4444 probe.
    std::vector<uint8_t> crop(size_t(kCrop) * kCrop * 4);
    for (int y = 0; y < kCrop; y++)
        std::memcpy(&crop[size_t(y) * kCrop * 4], &s.atlas->pixels[size_t(y) * size_t(s.atlas->width) * 4], size_t(kCrop) * 4);
    t0 = platform::now();
    bool uploaded = s.atlas->gpu() != nullptr;
    double upload_ms = (platform::now() - t0) * 1000;
    s.atlas->apply(false, true);  // the CPU copy goes, as T2D's markNonReadable
    check(uploaded, "atlas page on the GPU");
    RLOG("host", "atlas page decoded in %.1f ms, uploaded in %.1f ms", decode_ms, upload_ms);
    log_memory("atlas uploaded");

    // --- scene objects ---
    const int32_t main_tex = property_id("_MainTex"), color = property_id("_Color"), coloff = property_id("_Coloff");
    s.normal->props.set_texture(main_tex, s.atlas);
    s.ct->props.set_texture(main_tex, s.atlas);
    s.atlas_block.props.set_texture(main_tex, s.atlas);
    const float zero[4] = {0, 0, 0, 0}, red[4] = {1, 0.1f, 0.1f, 0.85f}, green[4] = {0.1f, 1, 0.2f, 0.85f};
    s.red.props.set_vector(color, zero);
    s.red.props.set_vector(coloff, red);
    s.green.props.set_vector(color, zero);
    s.green.props.set_vector(coloff, green);
    // 64 sprite meshes, each a 512x512-pixel cell of the page (page v runs up), so each sprite
    // shows a piece of the level art at about 1/28 scale.
    for (int i = 0; i < 64; i++) {
        int cx = i % 8, cy = i / 8;
        float u0 = float(cx * 512) / 4096, u1 = float(cx * 512 + 512) / 4096;
        float v1 = 1 - float(cy * 512) / 4096, v0 = 1 - float(cy * 512 + 512) / 4096;
        s.sprites.push_back(quad(9, 9, u0, v0, u1, v1));
    }
    s.fill = quad(60, 30, 0, 0, 1, 1);
    s.cam_rt = new RenderTexture();
    s.cam_rt->name = "cam_rt";
    s.cam_rt->width = 398;
    s.cam_rt->height = 224;
    s.cam_rt->filter = 0;
    check(s.cam_rt->create(), "RenderTexture 398x224");
    s.render_cam = camera("RenderCamera", -1, s.cam_rt, 2, {0.22f, 0.22f, 0.24f, 1});
    s.main_cam = camera("Main Camera", 0, nullptr, 2, {0, 0, 0, 1});
    float out_size[4] = {960, 544, 0, 0};
    s.crt->props.set_vector(property_id("_OutputSize"), out_size);
    s.crt->props.set_texture(main_tex, s.cam_rt);

    // --- frame 0: the scene, read back ---
    const RenderCounters rc0 = render_counters();
    const uint64_t draws0 = gfx::counters().draws;
    draw_frame(s, 0);
    const RenderCounters rc1 = render_counters();
    RLOG("probe", "frame 0: %llu DrawMesh queued, %llu device draws, %llu batches merging %llu items",
         (unsigned long long)(rc1.draw_mesh - rc0.draw_mesh), (unsigned long long)(gfx::counters().draws - draws0),
         (unsigned long long)(rc1.batches - rc0.batches), (unsigned long long)(rc1.batched_draws - rc0.batched_draws));
    check(rc1.batches > rc0.batches, "DrawMesh items batched");
    std::vector<uint8_t> cam_px;
    save_png("frame0-cam_rt", s.cam_rt, 398, 224, &cam_px);
    save_png("frame0-screen", nullptr, 960, 544);

    // --- BlitCopy into a second target, texel for texel ---
    {
        auto* copy = new RenderTexture();
        copy->width = 398;
        copy->height = 224;
        copy->filter = 0;
        copy->create();
        blit(s.cam_rt, copy, nullptr, 0);
        std::vector<uint8_t> px;
        bool ok = save_png("blitcopy", copy, 398, 224, &px);
        size_t diff = 0;
        if (ok && px.size() == cam_px.size())
            for (size_t i = 0; i < px.size(); i++) diff += px[i] != cam_px[i];
        check(ok && px.size() == cam_px.size() && diff == 0,
              "Graphics.Blit with Hidden/BlitCopy copies cam_rt exactly (" + std::to_string(diff) + " bytes differ)");
    }

    // --- CRT over the screen ---
    s.crt_mode = 1;
    draw_frame(s, 1);
    save_png("crt-screen", nullptr, 960, 544);
    s.crt_mode = 0;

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
    for (int f = 2; f < kFrames + 2; f++) {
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
         "%d frames of %d sprites + 2 fills: CPU work p50 %.2f / p90 %.2f / p99 %.2f / max %.2f ms; waits for the "
         "GPU and display p50 %.2f ms; frame interval p50 %.2f / p99 %.2f ms (%.1f fps); %.1f device draws and %.1f "
         "batches per frame",
         kFrames, kSprites, percentile(work, 0.5), percentile(work, 0.9), percentile(work, 0.99), percentile(work, 1.0),
         percentile(waits, 0.5), percentile(total, 0.5), percentile(total, 0.99), 1000.0 / std::max(0.001, percentile(total, 0.5)),
         draws_per_frame, batches_per_frame);
    // Keep the scene on the display a while, for the emulator's screenshots.
    for (int f = kFrames + 2; platform::now() - t_start < kHoldSeconds; f++) draw_frame(s, f);
    save_png("final-cam_rt", s.cam_rt, 398, 224);
    save_png("final-screen", nullptr, 960, 544);
    log_memory("end");
    gfx::gxm::MemoryStats g = gfx::gxm::memory_stats();
    RLOG("gxm", "%zu vertex and %zu fragment program variants, %zu scenes, %zu draws", g.vertex_programs,
         g.fragment_programs, g.scenes, g.draws);
    audio::shutdown();
    RLOG("host", "done in %.1f s: %d passed, %d failed", platform::now() - t_start, g_pass, g_fail);
    RLOG("host", "RESULT %s", g_fail == 0 ? "PASS" : "FAIL");
    log_close();
    sceKernelExitProcess(0);
    return 0;
}

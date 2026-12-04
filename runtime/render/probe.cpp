// Render probe: RADICAL_RENDER_PROBE=1 (optionally RADICAL_RENDER_PROBE_FRAME=n, default 0, and
// RADICAL_RENDER_PROBE_SHADER=<name>, default Hidden/BlitCopy, Radical's built-in copy shader).
//
// On that frame, after Start, it drives the game's own managed UnityEngine API through
// il2cpp_runtime_invoke, so every icall runs as the game would reach it. It names nothing of any
// game: its texture is made here, and it draws into the cameras the frame renders anyway.
//
//   phase 1 (before the cameras render): Shader.Find(<shader>), new Material(shader), a PNG made
//     here into new Texture2D(2, 2, ARGB32, false) with ImageConversion.LoadImage, quad Meshes
//     (vertices, uv, triangles), a 128x128 RenderTexture drawn with RenderTexture.active +
//     GL.Clear + GL.LoadPixelMatrix + SetPass + Graphics.DrawMeshNow, and Graphics.DrawMesh with
//     the frame's first camera (one with a MaterialPropertyBlock texture). Then the frame renders
//     as usual.
//   phase 2 (after the cameras, before present): Graphics.Blit(rt128, copy) with no material
//     (Hidden/BlitCopy from the built-in resources), checked byte for byte against rt128, and
//     Graphics.Blit(rt128, null, material) to the screen.
//
// PNGs go to work/render/ (the run directory's ../render, or RADICAL_RENDER_PROBE_DIR): probe1-backbuffer,
// probe1-target (the first camera's target, when it has one), probe1-rt128, probe2-blit-backbuffer, probe2-blitcopy.
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <string>
#include <vector>

#include "core/log.h"
#include "core/platform.h"
#include "core/profile.h"
#include "player/player.h"
#include "player/report.h"
#include "render/image.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

namespace radical::render {

namespace {

bool g_enabled = false, g_checked = false;
int g_probe_frame = 0;
bool g_running = false;
int g_pass = 0, g_fail = 0;

struct Probe {
    RenderTexture* target = nullptr;  // the first camera's target texture, if it has one
    Il2CppObject* camera = nullptr;    // the first camera's managed wrapper
    Il2CppObject* rt128 = nullptr;
    Il2CppObject* material = nullptr;
    std::vector<Il2CppGCHandle> handles;  // GC handles keeping what we made alive
} g;

void note(bool ok, const std::string& what) {
    (ok ? g_pass : g_fail)++;
    std::string line = std::string(ok ? "PASS " : "FAIL ") + "render: " + what;
    if (ok) RLOG("render-probe", "%s", line.c_str());
    else RERROR("render-probe", "%s", line.c_str());
    report::note_probe(line);
}

void keep(Il2CppObject* o) {
    if (o) g.handles.push_back(il2cpp::il2cpp_gchandle_new(o, false));
}

Il2CppClass* cls(const char* name) { return managed::find_class("UnityEngine", name); }

// A method by name and exact parameter types (Cecil spelling), searched up the class chain.
const MethodInfo* method(Il2CppClass* k, const char* name, std::initializer_list<const char*> params) {
    for (Il2CppClass* c = k; c; c = il2cpp::il2cpp_class_get_parent(c)) {
        void* iter = nullptr;
        while (const MethodInfo* m = il2cpp::il2cpp_class_get_methods(c, &iter)) {
            if (std::strcmp(il2cpp::il2cpp_method_get_name(m), name) != 0) continue;
            if (il2cpp::il2cpp_method_get_param_count(m) != params.size()) continue;
            bool match = true;
            uint32_t i = 0;
            for (const char* p : params) {
                if (managed::type_full_name(il2cpp::il2cpp_method_get_param(m, i++)) != p) {
                    match = false;
                    break;
                }
            }
            if (match) return m;
        }
    }
    return nullptr;
}

Il2CppObject* call(Il2CppClass* k, const char* name, std::initializer_list<const char*> params, void* self,
                   std::vector<void*> args, bool* ok = nullptr) {
    const MethodInfo* m = method(k, name, params);
    std::string what = (k ? managed::class_full_name(k) : std::string("?")) + "." + name;
    if (!m) {
        note(false, what + ": method not in this build");
        if (ok) *ok = false;
        return nullptr;
    }
    Il2CppObject* r = nullptr;
    bool good = managed::invoke(m, self, args.empty() ? nullptr : args.data(), what.c_str(), &r);
    if (!good) note(false, what + " threw");
    if (ok) *ok = good;
    return r;
}

Il2CppObject* construct(Il2CppClass* k, std::initializer_list<const char*> params, std::vector<void*> args) {
    Il2CppObject* o = il2cpp::il2cpp_object_new(k);
    bool ok = false;
    call(k, ".ctor", params, o, std::move(args), &ok);
    if (!ok) return nullptr;
    keep(o);
    return o;
}

Il2CppString* str(const char* s) { return il2cpp::il2cpp_string_new(s); }

Il2CppArray* new_array(const char* ns, const char* name, size_t n, size_t elem, const void* data) {
    Il2CppClass* k = managed::find_class(ns, name);
    Il2CppArray* a = il2cpp::il2cpp_array_new(k, n);
    if (data) std::memcpy(managed::array_data(a), data, n * elem);
    return a;
}

// A quad: corners right-top, right-bottom, left-top, left-bottom, triangles 0 1 2 and 2 1 3.
Il2CppObject* make_quad(float hw, float hh) {
    Il2CppClass* mesh_k = cls("Mesh");
    Il2CppObject* mesh = construct(mesh_k, {}, {});
    if (!mesh) return nullptr;
    const Vector3 v[4] = {{hw, hh, 0}, {hw, -hh, 0}, {-hw, hh, 0}, {-hw, -hh, 0}};
    const Vector2 uv[4] = {{1, 1}, {1, 0}, {0, 1}, {0, 0}};
    const int32_t tri[6] = {0, 1, 2, 2, 1, 3};
    call(mesh_k, "set_vertices", {"UnityEngine.Vector3[]"}, mesh, {new_array("UnityEngine", "Vector3", 4, 12, v)});
    call(mesh_k, "set_uv", {"UnityEngine.Vector2[]"}, mesh, {new_array("UnityEngine", "Vector2", 4, 8, uv)});
    call(mesh_k, "set_triangles", {"System.Int32[]"}, mesh, {new_array("System", "Int32", 6, 4, tri)});
    return mesh;
}

int32_t prop(const char* name) {
    Il2CppObject* r = call(cls("Shader"), "PropertyToID", {"System.String"}, nullptr, {str(name)});
    return r ? *static_cast<int32_t*>(il2cpp::il2cpp_object_unbox(r)) : -1;
}

void set_active(Il2CppObject* rt) { call(cls("RenderTexture"), "set_active", {"UnityEngine.RenderTexture"}, nullptr, {rt}); }

void gl_clear_color(float r, float gg, float b, float a) {
    bool depth = true, color = true;
    Color c{r, gg, b, a};
    call(cls("GL"), "Clear", {"System.Boolean", "System.Boolean", "UnityEngine.Color"}, nullptr, {&depth, &color, &c});
}

// Graphics.DrawMesh(mesh, matrix, material, layer, camera, ...) through whichever overload
// with a camera (and a property block, when one is given) the build kept.
void draw_mesh(Il2CppObject* mesh, const Matrix4& m, Il2CppObject* mat, Il2CppObject* camera, Il2CppObject* mpb) {
    Il2CppClass* g_k = cls("Graphics");
    Matrix4 mm = m;
    int32_t zero_a = 0, zero_b = 0, zero_c = 0;
    bool yes = true;
    const MethodInfo* best = nullptr;
    void* iter = nullptr;
    while (const MethodInfo* cand = il2cpp::il2cpp_class_get_methods(g_k, &iter)) {
        if (std::strcmp(il2cpp::il2cpp_method_get_name(cand), "DrawMesh") != 0) continue;
        uint32_t n = il2cpp::il2cpp_method_get_param_count(cand);
        bool has_matrix = false, has_camera = false, has_mpb = false;
        for (uint32_t i = 0; i < n; i++) {
            std::string t = managed::type_full_name(il2cpp::il2cpp_method_get_param(cand, i));
            has_matrix |= t == "UnityEngine.Matrix4x4";
            has_camera |= t == "UnityEngine.Camera";
            has_mpb |= t == "UnityEngine.MaterialPropertyBlock";
        }
        if (!has_matrix || !has_camera || (mpb && !has_mpb)) continue;
        if (!best || n < il2cpp::il2cpp_method_get_param_count(best)) best = cand;
    }
    if (!best) {
        note(false, "Graphics.DrawMesh: no overload with a matrix and a camera in this build");
        return;
    }
    std::vector<void*> args;
    int ints = 0;
    for (uint32_t i = 0; i < il2cpp::il2cpp_method_get_param_count(best); i++) {
        std::string t = managed::type_full_name(il2cpp::il2cpp_method_get_param(best, i));
        if (t == "UnityEngine.Mesh") args.push_back(mesh);
        else if (t == "UnityEngine.Matrix4x4") args.push_back(&mm);
        else if (t == "UnityEngine.Material") args.push_back(mat);
        else if (t == "UnityEngine.Camera") args.push_back(camera);
        else if (t == "UnityEngine.MaterialPropertyBlock") args.push_back(mpb);
        else if (t == "System.Int32") args.push_back(ints++ == 0 ? &zero_a : &zero_b);
        else if (t == "System.Boolean") args.push_back(&yes);
        else if (t == "UnityEngine.Rendering.ShadowCastingMode" || t == "UnityEngine.Rendering.LightProbeUsage") args.push_back(&zero_c);
        else args.push_back(nullptr);  // Transform probeAnchor, LightProbeProxyVolume
    }
    static bool logged = false;
    if (!logged) {
        logged = true;
        RLOG("render-probe", "     using %s", managed::method_full_name(best).c_str());
    }
    managed::invoke(best, nullptr, args.data(), "Graphics.DrawMesh");
}

std::string out_dir() {
    // RADICAL_RENDER_PROBE_DIR, or <work>/render (the run directory is <work>/run).
    const char* env = std::getenv("RADICAL_RENDER_PROBE_DIR");
    std::string d = env ? env : "../render";
    platform::make_dir(d);
    return d + "/";
}

void save(const char* file, RenderTexture* rt, int w, int h) {
    std::vector<uint8_t> rgba;
    if (!read_back(rt, 0, 0, w, h, rgba)) {
        note(false, std::string("read back for ") + file);
        return;
    }
    // Rows come bottom first; PNG wants top first.
    std::vector<uint8_t> flipped(rgba.size());
    size_t row = size_t(w) * 4;
    for (int y = 0; y < h; y++) std::memcpy(&flipped[size_t(y) * row], &rgba[size_t(h - 1 - y) * row], row);
    std::string path = out_dir() + file;
    bool ok = image::write_png(path, flipped.data(), w, h);
    note(ok, "wrote " + path + " (" + std::to_string(w) + "x" + std::to_string(h) + ")");
}

// A 16x16 PNG made here: a checkerboard of two colours with an opaque border, so the draws and
// their orientation can be seen in the shots.
Il2CppObject* probe_png_bytes() {
    const int n = 16;
    std::vector<uint8_t> rgba(size_t(n) * n * 4);
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++) {
            uint8_t* p = &rgba[(size_t(y) * n + x) * 4];
            const bool border = x == 0 || y == 0 || x == n - 1 || y == n - 1;
            const bool check = ((x / 4) + (y / 4)) & 1;
            p[0] = border ? 255 : check ? 230 : 40;
            p[1] = border ? 255 : check ? 120 : 160;
            p[2] = border ? 255 : check ? 30 : 220;
            p[3] = 255;
        }
    std::vector<uint8_t> png;
    if (!image::encode_png(rgba.data(), n, n, png)) return nullptr;
    return reinterpret_cast<Il2CppObject*>(new_array("System", "Byte", png.size(), 1, png.data()));
}

const char* probe_shader_name() {
    const char* e = std::getenv("RADICAL_RENDER_PROBE_SHADER");
    return e && *e ? e : "Hidden/BlitCopy";
}

void phase1(const std::vector<Camera*>& cameras) {
    Il2CppClass* shader_k = cls("Shader");
    Il2CppClass* mat_k = cls("Material");
    Il2CppClass* tex2d_k = cls("Texture2D");
    Il2CppClass* rt_k = cls("RenderTexture");
    Il2CppClass* mpb_k = cls("MaterialPropertyBlock");
    Il2CppClass* graphics_k = cls("Graphics");
    Il2CppClass* gl_k = cls("GL");

    const char* shader_name = probe_shader_name();
    Il2CppObject* shader = call(shader_k, "Find", {"System.String"}, nullptr, {str(shader_name)});
    note(shader && managed::cached_ptr(shader), std::string("Shader.Find(\"") + shader_name + "\")");
    if (!shader) return;
    Il2CppObject* mat = construct(mat_k, {"UnityEngine.Shader"}, {shader});
    note(mat != nullptr, "new Material(shader)");
    if (!mat) return;
    g.material = mat;

    Il2CppObject* bytes = probe_png_bytes();
    note(bytes != nullptr, "a 16x16 PNG encoded for LoadImage");
    int32_t w2 = 2, h2 = 2, argb32 = 5;
    bool mip = false;
    Il2CppObject* tex = construct(tex2d_k, {"System.Int32", "System.Int32", "UnityEngine.TextureFormat", "System.Boolean"},
                                  {&w2, &h2, &argb32, &mip});
    if (tex && bytes) {
        bool non_readable = false;
        Il2CppObject* r = call(managed::find_class("UnityEngine", "ImageConversion"), "LoadImage",
                               {"UnityEngine.Texture2D", "System.Byte[]", "System.Boolean"}, nullptr, {tex, bytes, &non_readable});
        bool loaded = r && *static_cast<bool*>(il2cpp::il2cpp_object_unbox(r));
        auto* native = object_cast<Texture2D>(managed::cached_ptr(tex));
        note(loaded && native && native->width == 16 && native->height == 16,
             "ImageConversion.LoadImage -> " +
                 (native ? std::to_string(native->width) + "x" + std::to_string(native->height) : "?"));
        int32_t point = 0;
        call(tex2d_k, "set_filterMode", {"UnityEngine.FilterMode"}, tex, {&point});
    }
    call(mat_k, "set_mainTexture", {"UnityEngine.Texture"}, mat, {tex});

    Il2CppObject* quad200 = make_quad(100, 100);
    Il2CppObject* quad64 = make_quad(64, 64);
    note(quad200 && quad64, "new Mesh() with vertices, uv, triangles");

    // Immediate drawing into a 128x128 render texture.
    int32_t s128 = 128, depth0 = 0, rtf_argb32 = 0, rw_default = 0;
    Il2CppObject* rt128 = construct(rt_k, {"System.Int32", "System.Int32", "System.Int32", "UnityEngine.RenderTextureFormat",
                                           "UnityEngine.RenderTextureReadWrite"},
                                    {&s128, &s128, &depth0, &rtf_argb32, &rw_default});
    call(rt_k, "Create", {}, rt128, {});
    g.rt128 = rt128;
    set_active(rt128);
    gl_clear_color(0.10f, 0.12f, 0.35f, 1.0f);
    float l = -64, r = 64, b = -64, t = 64;
    call(gl_k, "LoadPixelMatrix", {"System.Single", "System.Single", "System.Single", "System.Single"}, nullptr, {&l, &r, &b, &t});
    int32_t pass0 = 0;
    Il2CppObject* sp = call(mat_k, "SetPass", {"System.Int32"}, mat, {&pass0});
    note(sp && *static_cast<bool*>(il2cpp::il2cpp_object_unbox(sp)), "Material.SetPass(0)");
    Matrix4 small = Matrix4::trs({0, 0, 0}, {0, 0, 0.3826834f, 0.9238795f}, {0.7f, 0.7f, 1});  // rotated 45 degrees
    call(graphics_k, "DrawMeshNow", {"UnityEngine.Mesh", "UnityEngine.Matrix4x4"}, nullptr, {quad64, &small});
    set_active(nullptr);

    // Queued draws into the frame's first camera, whatever the game set up.
    Camera* first = cameras.empty() ? nullptr : cameras.front();
    g.camera = first ? managed::wrapper_of(first) : nullptr;
    g.target = first && first->target_texture && !first->target_texture->is_destroyed()
                   ? dynamic_cast<RenderTexture*>(first->target_texture)
                   : nullptr;
    note(g.camera != nullptr, "the frame's first camera has a managed wrapper (" + std::to_string(cameras.size()) +
                                  " camera(s) this frame)");
    if (!g.camera) return;
    Il2CppObject* mpb = construct(mpb_k, {}, {});
    int32_t main_tex = prop("_MainTex");
    call(mpb_k, "SetTexture", {"System.Int32", "UnityEngine.Texture"}, mpb, {&main_tex, rt128});
    // The PNG's texture on the left, the 128x128 target on the right (through the block), in front
    // of the camera at its own position, sized to its view (laid out for an orthographic size of 112).
    Vector3 at = first->game_object && first->game_object->transform() ? first->game_object->transform()->position()
                                                                       : Vector3{0, 0, 0};
    const float k = first->orthographic ? first->orthographic_size / 112.0f : 0.05f;
    auto place = [&](float x, float y, float z) {
        return Matrix4::trs({at.x + x * k, at.y + y * k, at.z + z}, {0, 0, 0, 1}, {k, k, 1});
    };
    draw_mesh(quad200, place(-90, 0, 10), mat, g.camera, nullptr);
    draw_mesh(quad64, place(125, 40, 9), mat, g.camera, mpb);
}

void phase2(int win_w, int win_h) {
    Il2CppClass* rt_k = cls("RenderTexture");
    Il2CppClass* graphics_k = cls("Graphics");
    if (!g.rt128) return;
    auto* src = object_cast<RenderTexture>(managed::cached_ptr(g.rt128));
    int32_t s128 = 128, depth0 = 0, rtf_argb32 = 0, rw_default = 0;
    Il2CppObject* copy = construct(rt_k, {"System.Int32", "System.Int32", "System.Int32", "UnityEngine.RenderTextureFormat",
                                          "UnityEngine.RenderTextureReadWrite"},
                                   {&s128, &s128, &depth0, &rtf_argb32, &rw_default});
    call(graphics_k, "Blit", {"UnityEngine.Texture", "UnityEngine.RenderTexture"}, nullptr, {g.rt128, copy});
    auto* dst = copy ? object_cast<RenderTexture>(managed::cached_ptr(copy)) : nullptr;
    std::vector<uint8_t> a, b;
    note(src && dst && read_back(src, 0, 0, 128, 128, a) && read_back(dst, 0, 0, 128, 128, b) && a == b,
         "Graphics.Blit(rt128, copy) with no material (Hidden/BlitCopy): the copy matches byte for byte");
    save("probe2-blitcopy.png", dst, 128, 128);
    if (g.material)
        call(graphics_k, "Blit", {"UnityEngine.Texture", "UnityEngine.RenderTexture", "UnityEngine.Material"}, nullptr,
             {g.rt128, nullptr, g.material});
    save("probe2-blit-backbuffer.png", nullptr, win_w, win_h);
}

bool active_frame() {
    if (!g_checked) {
        g_checked = true;
        g_enabled = std::getenv("RADICAL_RENDER_PROBE") != nullptr;
        if (const char* f = std::getenv("RADICAL_RENDER_PROBE_FRAME")) g_probe_frame = std::atoi(f);
        if (g_enabled) RLOG("render-probe", "enabled, on frame %d", g_probe_frame);
    }
    return g_enabled && !g_running && frame_number() == g_probe_frame && device();
}

}  // namespace

void probe_before_cameras(const std::vector<Camera*>& cameras) {
    if (!active_frame()) return;
    g_running = true;
    std::string phase = icalls::current_phase();
    icalls::set_phase("render probe phase 1");
    phase1(cameras);
    icalls::set_phase(phase);
    g_running = false;
}

// RADICAL_RENDER_SHOT=n,m,...: saves the back buffer after the cameras of those frames, as
// shot-<frame>-backbuffer.png, and each camera's target texture, as shot-<frame>-rt-<camera>.png
// (the camera's GameObject name, with anything but letters, digits, '-' and '_' as '_'; a target
// two cameras share is saved once, under the first one's name).
void screenshots(const std::vector<Camera*>& cameras) {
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
    if (frames.empty() || std::find(frames.begin(), frames.end(), f) == frames.end() || !device()) return;
    // Reading back and encoding the PNGs is test tooling, not the frame's work: left out of every per-frame figure.
    profile::Excluded tooling;
    int bw = 0, bh = 0;
    device()->backbuffer_size(bw, bh);
    std::string base = "shot-" + std::to_string(f);
    save((base + "-backbuffer.png").c_str(), nullptr, bw, bh);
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
        save((base + "-rt-" + name + ".png").c_str(), rt, rt->width, rt->height);
    }
}

void probe_after_cameras(const std::vector<Camera*>& cameras, const CameraHooks& hooks) {
    screenshots(cameras);
    if (!active_frame()) return;
    g_running = true;
    std::string phase = icalls::current_phase();
    icalls::set_phase("render probe phase 2");
    int bw = 0, bh = 0;
    device()->backbuffer_size(bw, bh);
    save("probe1-backbuffer.png", nullptr, bw, bh);
    if (g.target) save("probe1-target.png", g.target, g.target->width, g.target->height);
    if (g.rt128) save("probe1-rt128.png", object_cast<RenderTexture>(managed::cached_ptr(g.rt128)), 128, 128);
    phase2(bw, bh);
    RLOG("render-probe", "%d passed, %d failed", g_pass, g_fail);
    report::note_probe("render probe: " + std::to_string(g_pass) + " passed, " + std::to_string(g_fail) + " failed");
    icalls::set_phase(phase);
    g_running = false;
}

}  // namespace radical::render

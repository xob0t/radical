// Render probe: RADICAL_RENDER_PROBE=1 (optionally RADICAL_RENDER_PROBE_FRAME=n, default 0).
//
// On that frame, after Start, it drives the game's own managed UnityEngine API through
// il2cpp_runtime_invoke, so every icall runs as the game would reach it:
//
//   phase 1 (before the cameras render): Shader.Find("Unlit/NormalShader") and
//     "Unlit/ColorTransformShader", new Material(shader), a Resources TextAsset PNG (an atlas
//     page) into new Texture2D(2, 2, ARGB32, false) with ImageConversion.LoadImage, quad Meshes
//     (vertices, uv, triangles as T2D builds them), a 128x128 RenderTexture drawn with
//     RenderTexture.active + GL.Clear + GL.LoadPixelMatrix + SetPass + Graphics.DrawMeshNow,
//     and Graphics.DrawMesh with UnityMain.m_RenderCamera (one with a MaterialPropertyBlock
//     texture, two ColorTransform fills whose call order is the opposite of their z order).
//     Then the frame renders as usual: RenderCamera into UnityMain.cam_rt (398x224), the game's
//     OnRenderImage Blits it to the screen.
//   phase 2 (after the cameras, before present): Unlit/CRTShader through
//     Graphics.Blit(cam_rt, null, crt) at the window's size, and Graphics.Blit(cam_rt, copy)
//     with no material (Unity's Hidden/BlitCopy from the built-in resources).
//
// PNGs go to work/render/ (the run directory's ../render, or RADICAL_RENDER_PROBE_DIR): probe1-backbuffer, probe1-cam_rt,
// probe1-rt128, probe2-crt-backbuffer, probe2-blitcopy.
#include <windows.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <string>
#include <vector>

#include "assets/assets.h"
#include "core/log.h"
#include "player/player.h"
#include "player/report.h"
#include "player/stats.h"
#include "render/image.h"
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
    Il2CppObject* cam_rt = nullptr;
    Il2CppObject* render_camera = nullptr;
    Il2CppObject* rt128 = nullptr;
    Il2CppObject* normal = nullptr;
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

// A quad as T2D builds its meshes: corners right-top, right-bottom, left-top, left-bottom,
// triangles 0 1 2 and 2 1 3.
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

Matrix4 trs(float x, float y, float z) { return Matrix4::trs({x, y, z}, {0, 0, 0, 1}, {1, 1, 1}); }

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

void set_vector(Il2CppClass* k, Il2CppObject* self, int32_t id, float x, float y, float z, float w) {
    Vector4 v{x, y, z, w};
    call(k, "SetVector", {"System.Int32", "UnityEngine.Vector4"}, self, {&id, &v});
}

void set_color(Il2CppClass* k, Il2CppObject* self, int32_t id, float r, float gg, float b, float a) {
    Color c{r, gg, b, a};
    call(k, "SetColor", {"System.Int32", "UnityEngine.Color"}, self, {&id, &c});
}

std::string out_dir() {
    // RADICAL_RENDER_PROBE_DIR, or <work>/render (the run directory is <work>/run).
    const char* env = std::getenv("RADICAL_RENDER_PROBE_DIR");
    std::string d = env ? env : "../render";
    CreateDirectoryA(d.c_str(), nullptr);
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

Il2CppObject* text_asset_bytes(const char* path) {
    serialize::AssetDatabase& db = assets::db();
    for (serialize::ObjectHandle h : db.find_resources(path)) {
        const serialize::unity::TextAsset* t = db.get<serialize::unity::TextAsset>(h);
        if (!t) continue;
        return reinterpret_cast<Il2CppObject*>(new_array("System", "Byte", t->bytes.size(), 1, t->bytes.data()));
    }
    return nullptr;
}

void phase1() {
    Il2CppClass* shader_k = cls("Shader");
    Il2CppClass* mat_k = cls("Material");
    Il2CppClass* tex2d_k = cls("Texture2D");
    Il2CppClass* rt_k = cls("RenderTexture");
    Il2CppClass* mpb_k = cls("MaterialPropertyBlock");
    Il2CppClass* graphics_k = cls("Graphics");
    Il2CppClass* gl_k = cls("GL");

    Il2CppObject* normal = call(shader_k, "Find", {"System.String"}, nullptr, {str("Unlit/NormalShader")});
    note(normal && managed::cached_ptr(normal), "Shader.Find(\"Unlit/NormalShader\")");
    Il2CppObject* ct = call(shader_k, "Find", {"System.String"}, nullptr, {str("Unlit/ColorTransformShader")});
    note(ct && managed::cached_ptr(ct), "Shader.Find(\"Unlit/ColorTransformShader\")");
    if (!normal || !ct) return;
    Il2CppObject* mat = construct(mat_k, {"UnityEngine.Shader"}, {normal});
    Il2CppObject* ct_mat = construct(mat_k, {"UnityEngine.Shader"}, {ct});
    note(mat && ct_mat, "new Material(shader) for both");
    g.normal = mat;

    Il2CppObject* bytes = text_asset_bytes("texturepack/texturepack0");
    note(bytes != nullptr, "TextAsset texturepack/texturepack0 from the Resources container");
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
        note(loaded && native, "ImageConversion.LoadImage -> " +
                                   (native ? std::to_string(native->width) + "x" + std::to_string(native->height) : "?"));
        int32_t point = 0;
        call(tex2d_k, "set_filterMode", {"UnityEngine.FilterMode"}, tex, {&point});
    }
    call(mat_k, "set_mainTexture", {"UnityEngine.Texture"}, mat, {tex});
    call(mat_k, "set_mainTexture", {"UnityEngine.Texture"}, ct_mat, {tex});

    Il2CppObject* quad200 = make_quad(100, 100);
    Il2CppObject* quad64 = make_quad(64, 64);
    Il2CppObject* quad40 = make_quad(30, 30);
    note(quad200 && quad64 && quad40, "new Mesh() with vertices, uv, triangles");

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

    // The game's own 398x224 target and render camera.
    Il2CppClass* um = managed::find_class("Assembly-CSharp.dll", "com.twissgreen.unity", "UnityMain");
    managed::static_field(um, "cam_rt", &g.cam_rt);
    managed::static_field(um, "m_RenderCamera", &g.render_camera);
    note(g.cam_rt && g.render_camera, "UnityMain.cam_rt and m_RenderCamera exist after Start");
    if (!g.cam_rt || !g.render_camera) return;
    set_active(g.cam_rt);
    gl_clear_color(0.22f, 0.22f, 0.24f, 1.0f);
    set_active(nullptr);

    Il2CppObject* mpb = construct(mpb_k, {}, {});
    int32_t main_tex = prop("_MainTex");
    call(mpb_k, "SetTexture", {"System.Int32", "UnityEngine.Texture"}, mpb, {&main_tex, rt128});
    // The atlas page on the left, the 128x128 target on the right (through the block).
    draw_mesh(quad200, trs(-90, 0, 10), mat, g.render_camera, nullptr);
    draw_mesh(quad64, trs(125, 40, 9), mat, g.render_camera, mpb);
    // fillRect-style ColorTransform quads: red called first but nearer (z 2), green second but
    // farther (z 20). Back-to-front sorting puts red on top.
    int32_t color_id = prop("_Color"), coloff_id = prop("_Coloff");
    Il2CppObject* red = construct(mpb_k, {}, {});
    Il2CppObject* green = construct(mpb_k, {}, {});
    set_color(mpb_k, red, color_id, 0, 0, 0, 0);
    set_vector(mpb_k, red, coloff_id, 1, 0.1f, 0.1f, 0.85f);
    set_color(mpb_k, green, color_id, 0, 0, 0, 0);
    set_vector(mpb_k, green, coloff_id, 0.1f, 1, 0.2f, 0.85f);
    draw_mesh(quad40, trs(110, -60, 2), ct_mat, g.render_camera, red);
    draw_mesh(quad40, trs(140, -75, 20), ct_mat, g.render_camera, green);
    // A tinted copy of the atlas through ColorTransformShader's multiply and offset.
    Il2CppObject* tint = construct(mpb_k, {}, {});
    set_color(mpb_k, tint, color_id, 1.0f, 0.55f, 0.25f, 1.0f);
    set_vector(mpb_k, tint, coloff_id, 0.0f, 0.0f, 0.15f, 0.0f);
    draw_mesh(quad64, trs(40, -60, 8), ct_mat, g.render_camera, tint);
}

void phase2(int win_w, int win_h) {
    Il2CppClass* shader_k = cls("Shader");
    Il2CppClass* mat_k = cls("Material");
    Il2CppClass* rt_k = cls("RenderTexture");
    Il2CppClass* graphics_k = cls("Graphics");
    Il2CppObject* crt = call(shader_k, "Find", {"System.String"}, nullptr, {str("Unlit/CRTShader")});
    note(crt && managed::cached_ptr(crt), "Shader.Find(\"Unlit/CRTShader\")");
    if (!crt || !g.cam_rt) return;
    Il2CppObject* crt_mat = construct(mat_k, {"UnityEngine.Shader"}, {crt});
    set_vector(mat_k, crt_mat, prop("_OutputSize"), float(win_w), float(win_h), 0, 0);
    call(graphics_k, "Blit", {"UnityEngine.Texture", "UnityEngine.RenderTexture", "UnityEngine.Material"}, nullptr,
         {g.cam_rt, nullptr, crt_mat});
    int32_t w = 398, h = 224, depth0 = 0, rtf_argb32 = 0, rw_default = 0;
    Il2CppObject* copy = construct(rt_k, {"System.Int32", "System.Int32", "System.Int32", "UnityEngine.RenderTextureFormat",
                                          "UnityEngine.RenderTextureReadWrite"},
                                   {&w, &h, &depth0, &rtf_argb32, &rw_default});
    call(graphics_k, "Blit", {"UnityEngine.Texture", "UnityEngine.RenderTexture"}, nullptr, {g.cam_rt, copy});
    save("probe2-crt-backbuffer.png", nullptr, win_w, win_h);
    save("probe2-blitcopy.png", object_cast<RenderTexture>(managed::cached_ptr(copy)), 398, 224);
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
    phase1();
    icalls::set_phase(phase);
    g_running = false;
}

// RADICAL_RENDER_SHOT=n,m,...: saves the back buffer (and UnityMain.cam_rt when the game has
// one) after the cameras of those frames, as shot-<frame>-backbuffer.png / -cam_rt.png.
void screenshots() {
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
    // Reading back and encoding the PNGs is test tooling, not the frame's work.
    LARGE_INTEGER t0, t1, freq;
    QueryPerformanceCounter(&t0);
    int bw = 0, bh = 0;
    device()->backbuffer_size(bw, bh);
    std::string base = "shot-" + std::to_string(f);
    save((base + "-backbuffer.png").c_str(), nullptr, bw, bh);
    Il2CppObject* cam_rt = nullptr;
    Il2CppClass* um = managed::find_class("Assembly-CSharp.dll", "com.twissgreen.unity", "UnityMain");
    if (um && managed::static_field(um, "cam_rt", &cam_rt) && cam_rt)
        if (auto* rt = object_cast<RenderTexture>(managed::cached_ptr(cam_rt))) save((base + "-cam_rt.png").c_str(), rt, rt->width, rt->height);
    QueryPerformanceCounter(&t1);
    QueryPerformanceFrequency(&freq);
    player::stats::exclude(double(t1.QuadPart - t0.QuadPart) / double(freq.QuadPart));
}

void probe_after_cameras(const std::vector<Camera*>& cameras, const CameraHooks& hooks) {
    screenshots();
    if (!active_frame()) return;
    g_running = true;
    std::string phase = icalls::current_phase();
    icalls::set_phase("render probe phase 2");
    int bw = 0, bh = 0;
    device()->backbuffer_size(bw, bh);
    save("probe1-backbuffer.png", nullptr, bw, bh);
    if (g.cam_rt) save("probe1-cam_rt.png", object_cast<RenderTexture>(managed::cached_ptr(g.cam_rt)), 398, 224);
    if (g.rt128) save("probe1-rt128.png", object_cast<RenderTexture>(managed::cached_ptr(g.rt128)), 128, 128);
    phase2(bw, bh);
    RLOG("render-probe", "%d passed, %d failed", g_pass, g_fail);
    report::note_probe("render probe: " + std::to_string(g_pass) + " passed, " + std::to_string(g_fail) + " failed");
    icalls::set_phase(phase);
    g_running = false;
}

}  // namespace radical::render

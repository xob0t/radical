// Test probes: engine APIs called through the game's own managed UnityEngine wrappers with
// il2cpp_runtime_invoke, so our icalls run exactly as the game would reach them, without
// needing the game to get past its Steam check.
//
//   radical --game <dir> --probe all            (or a comma-separated list of the names below)
//
//   resources  Resources.Load(string, Type) of a TextAsset and an AudioClip from the data's
//              Resources container; type filtering, case, identity, TextAsset.bytes/text,
//              AudioClip.length, UnloadUnusedAssets + AsyncOperation.isDone
//   find       Object.FindObjectsByType for Camera, Transform, Behaviour, MonoBehaviour,
//              GameObject; Resources.FindObjectsOfTypeAll when the build has it
//   scene      level0 as managed code sees it: names, camera properties, transforms, the
//              UnityMain instance and its deserialized field
//   settings   Time, QualitySettings and Application values from globalgamemanagers
//   prefs      PlayerPrefs set, Save, reload from the file, get, HasKey, type mismatch
//   fields     every MonoBehaviour in the data loaded, its managed fields read
#include <cctype>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <functional>
#include <sstream>

#include "assets/asset_objects.h"
#include "assets/assets.h"
#include "assets/scene.h"
#include "assets/settings.h"
#include "core/log.h"
#include "gfx/device.h"
#include "input/devices.h"
#include "input/input.h"
#include "player/player.h"
#include "player/report.h"
#include "player/test_calls.h"
#include "scripting/managed.h"

namespace radical::player {

namespace {

int g_pass = 0, g_fail = 0;

void check(bool ok, const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    (ok ? g_pass : g_fail)++;
    std::string line = std::string(ok ? "PASS " : "FAIL ") + buf;
    if (ok) RLOG("probe", "%s", line.c_str());
    else RERROR("probe", "%s", line.c_str());
    report::note_probe(line);
}

void info(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    RLOG("probe", "     %s", buf);
    report::note_probe(std::string("     ") + buf);
}

// A method by name and parameter types (Cecil spelling), or null.
const MethodInfo* method(Il2CppClass* k, const char* name, std::initializer_list<const char*> params) {
    for (Il2CppClass* c = k; c; c = il2cpp::il2cpp_class_get_parent(c)) {
        void* iter = nullptr;
        while (const MethodInfo* m = il2cpp::il2cpp_class_get_methods(c, &iter)) {
            if (std::strcmp(il2cpp::il2cpp_method_get_name(m), name) != 0) continue;
            if (il2cpp::il2cpp_method_get_param_count(m) != params.size()) continue;
            uint32_t i = 0;
            bool match = true;
            for (const char* p : params)
                if (managed::type_full_name(il2cpp::il2cpp_method_get_param(m, i++)) != p) match = false;
            if (match) return m;
        }
    }
    return nullptr;
}

Il2CppClass* engine(const char* name) { return managed::find_class("UnityEngine", name); }

Il2CppObject* type_object(Il2CppClass* k) {
    return k ? il2cpp::il2cpp_type_get_object(il2cpp::il2cpp_class_get_type(k)) : nullptr;
}

// Invokes; null result (and a FAIL) on a missing method or an exception.
Il2CppObject* call(const MethodInfo* m, void* self, void** args, const char* what, bool* ok = nullptr) {
    if (ok) *ok = false;
    if (!m) {
        check(false, "%s: method not in this build", what);
        return nullptr;
    }
    Il2CppObject* r = nullptr;
    bool good = managed::invoke(m, self, args, what, &r);
    if (!good) check(false, "%s threw (see the managed exceptions in the report)", what);
    if (ok) *ok = good;
    return r;
}

template <class T>
T unbox(Il2CppObject* o) {
    T v{};
    if (o) std::memcpy(&v, il2cpp::il2cpp_object_unbox(o), sizeof v);
    return v;
}

Il2CppObject* get(Il2CppObject* obj, const char* getter) {
    if (!obj) return nullptr;
    const MethodInfo* m = method(il2cpp::il2cpp_object_get_class(obj), getter, {});
    return call(m, obj, nullptr, getter);
}

std::string str(Il2CppObject* s) { return managed::to_utf8(reinterpret_cast<Il2CppString*>(s)); }

std::string name_of(Il2CppObject* obj) { return obj ? str(get(obj, "get_name")) : std::string("null"); }

std::string class_name(Il2CppObject* obj) {
    return obj ? managed::class_full_name(il2cpp::il2cpp_object_get_class(obj)) : std::string("null");
}

// Resources.Load(string, Type).
Il2CppObject* resources_load(const std::string& path, Il2CppClass* type) {
    static const MethodInfo* m = method(engine("Resources"), "Load", {"System.String", "System.Type"});
    void* args[2] = {il2cpp::il2cpp_string_new(path.c_str()), type_object(type)};
    std::string what = "Resources.Load(\"" + path + "\", " + managed::class_full_name(type) + ")";
    return call(m, nullptr, args, what.c_str());
}

std::vector<Il2CppObject*> array_items(Il2CppObject* arr) {
    std::vector<Il2CppObject*> out;
    if (!arr) return out;
    auto* a = reinterpret_cast<Il2CppArray*>(arr);
    auto** items = static_cast<Il2CppObject**>(managed::array_data(a));
    for (uint32_t i = 0; i < il2cpp::il2cpp_array_length(a); i++) out.push_back(items[i]);
    return out;
}

std::vector<Il2CppObject*> find_objects(Il2CppClass* type, int32_t inactive, int32_t sort) {
    static const MethodInfo* m = method(engine("Object"), "FindObjectsByType",
                                        {"System.Type", "UnityEngine.FindObjectsInactive", "UnityEngine.FindObjectsSortMode"});
    void* args[3] = {type_object(type), &inactive, &sort};
    std::string what = "Object.FindObjectsByType(" + managed::class_full_name(type) + ")";
    return array_items(call(m, nullptr, args, what.c_str()));
}

// The first Resources container entry of a class.
std::string first_resource_of(int32_t class_id) {
    const serialize::unity::ResourceManager* rm = assets::db().resource_manager();
    if (!rm) return std::string();
    serialize::SerializedFile* ggm = assets::db().file("globalgamemanagers");
    for (const auto& e : rm->container) {
        serialize::ObjectHandle h = assets::db().resolve(ggm, e.object);
        if (h && h.info->class_id == class_id) return e.path;
    }
    return std::string();
}

std::string upper(std::string s) {
    for (char& c : s) c = char(std::toupper((unsigned char)c));
    return s;
}

void probe_resources() {
    Il2CppClass* text_asset = engine("TextAsset");
    Il2CppClass* audio_clip = engine("AudioClip");
    Il2CppClass* object = managed::classes.object;

    // TextAsset
    std::string tpath = first_resource_of(49);
    std::vector<serialize::ObjectHandle> th = assets::db().find_resources(tpath);
    check(!tpath.empty() && !th.empty(), "Resources container has a TextAsset: \"%s\"", tpath.c_str());
    if (!th.empty()) {
        serialize::unity::TextAsset data;
        assets::db().load_into(th[0], serialize::unity::TextAsset::kFields, &data);
        Il2CppObject* ta = resources_load(tpath, text_asset);
        check(ta && class_name(ta) == "UnityEngine.TextAsset", "Load(\"%s\", TextAsset) -> %s", tpath.c_str(),
              class_name(ta).c_str());
        check(name_of(ta) == data.name, "TextAsset.name = \"%s\" (data \"%s\")", name_of(ta).c_str(), data.name.c_str());
        Il2CppObject* bytes = get(ta, "get_bytes");
        uint32_t n = bytes ? il2cpp::il2cpp_array_length(reinterpret_cast<Il2CppArray*>(bytes)) : 0;
        bool same = bytes && n == data.bytes.size() &&
                    std::memcmp(managed::array_data(reinterpret_cast<Il2CppArray*>(bytes)), data.bytes.data(), n) == 0;
        check(same, "TextAsset.bytes: %u bytes, identical to the data (%zu)", n, data.bytes.size());
        if (const MethodInfo* gt = method(text_asset, "get_text", {})) {
            std::string text = str(call(gt, ta, nullptr, "TextAsset.text"));
            info("TextAsset.text: %zu UTF-8 bytes", text.size());
        } else {
            info("TextAsset.text: getter stripped from this build");
        }
        Il2CppObject* again = resources_load(upper(tpath), object);
        check(again == ta, "Load(\"%s\", Object) is the same managed object", upper(tpath).c_str());
        Il2CppObject* wrong = resources_load(tpath, audio_clip);
        check(!wrong, "Load(\"%s\", AudioClip) -> null (type filter)", tpath.c_str());
    }

    // AudioClip
    std::string apath = first_resource_of(83);
    check(!apath.empty(), "Resources container has an AudioClip: \"%s\"", apath.c_str());
    if (!apath.empty()) {
        Il2CppObject* clip = resources_load(apath, audio_clip);
        check(clip && class_name(clip) == "UnityEngine.AudioClip", "Load(\"%s\", AudioClip) -> %s", apath.c_str(),
              class_name(clip).c_str());
        auto* native = clip ? object_from_ptr(managed::cached_ptr(clip)) : nullptr;
        auto* nc = dynamic_cast<AudioClip*>(native);
        float len = unbox<float>(get(clip, "get_length"));
        check(nc && len == nc->length && len > 0, "AudioClip.length = %.6g s (data %.6g)", len, nc ? nc->length : -1.0f);
        if (nc)
            info("AudioClip '%s': %d ch, %d Hz, %lld samples (FSB5 header), load type %d, ambisonic %d, format %d, %s @%llu+%llu",
                 nc->name.c_str(), nc->channels, nc->frequency, (long long)nc->samples(), nc->load_type, nc->ambisonic,
                 nc->compression_format, nc->resource.path.c_str(), (unsigned long long)nc->resource.offset,
                 (unsigned long long)nc->resource.size);
        if (nc && nc->samples() > 0 && nc->frequency > 0) {
            double l = double(nc->samples()) / nc->frequency;
            check(std::fabs(l - nc->length) < 0.01, "samples / frequency = %.6g s matches m_Length", l);
        }
        Il2CppObject* as_object = resources_load(apath, object);
        check(as_object == clip, "Load(\"%s\", Object) is the same managed object", apath.c_str());
    }

    Il2CppObject* none = resources_load("radical/does/not/exist", object);
    check(!none, "Load of a missing path -> null");

    // UnloadUnusedAssets -> AsyncOperation, done at once.
    Il2CppObject* op = call(method(engine("Resources"), "UnloadUnusedAssets", {}), nullptr, nullptr,
                            "Resources.UnloadUnusedAssets");
    bool done = unbox<bool>(get(op, "get_isDone"));
    check(op && done, "Resources.UnloadUnusedAssets() -> %s, isDone %d", class_name(op).c_str(), done);
}

void probe_find() {
    std::vector<Il2CppObject*> cams = find_objects(managed::classes.camera, 0, 1);
    std::string names;
    for (Il2CppObject* c : cams) names += (names.empty() ? "" : ", ") + name_of(c);
    check(cams.size() == 3, "FindObjectsByType(Camera): %zu: %s", cams.size(), names.c_str());
    check(find_objects(managed::classes.transform, 0, 0).size() == 3, "FindObjectsByType(Transform): 3");
    check(find_objects(managed::classes.game_object, 0, 0).size() == 3, "FindObjectsByType(GameObject): 3");
    std::vector<Il2CppObject*> scripts = find_objects(managed::classes.mono_behaviour, 0, 0);
    check(scripts.size() == 1 && class_name(scripts[0]) == "com.twissgreen.unity.UnityMain",
          "FindObjectsByType(MonoBehaviour): %zu (%s)", scripts.size(), scripts.empty() ? "" : class_name(scripts[0]).c_str());
    size_t behaviours = find_objects(managed::classes.behaviour, 0, 0).size();
    check(behaviours == 5, "FindObjectsByType(Behaviour): %zu (3 cameras, AudioListener, UnityMain)", behaviours);
    check(find_objects(engine("TextAsset"), 1, 0).empty(), "FindObjectsByType(TextAsset): no assets");

    const MethodInfo* all = method(engine("Resources"), "FindObjectsOfTypeAll", {"System.Type"});
    if (all) {
        void* args[1] = {type_object(managed::classes.camera)};
        size_t n = array_items(call(all, nullptr, args, "Resources.FindObjectsOfTypeAll(Camera)")).size();
        check(n == 3, "Resources.FindObjectsOfTypeAll(Camera): %zu", n);
    } else {
        info("Resources.FindObjectsOfTypeAll: stripped from this build (no managed method, no icall)");
    }
}

void probe_scene() {
    struct Want {
        const char* name;
        float depth, size;
        int clear;
        uint32_t mask;
        float z;
    };
    const Want want[] = {{"RenderCamera", -1, 112, 4, 0xffffffffu, -1},
                         {"Black Background", -2, 5, 2, 0, 0},
                         {"Main Camera", 0, 112, 2, 0xffffffffu, -1}};
    std::vector<Il2CppObject*> cams = find_objects(managed::classes.camera, 0, 1);
    for (const Want& w : want) {
        Il2CppObject* cam = nullptr;
        for (Il2CppObject* c : cams)
            if (name_of(c) == w.name) cam = c;
        if (!cam) {
            check(false, "camera '%s' found", w.name);
            continue;
        }
        float depth = unbox<float>(get(cam, "get_depth"));
        Il2CppObject* tr = get(cam, "get_transform");
        Vector3 pos{};
        if (const MethodInfo* gp = method(managed::classes.transform, "get_position", {}))
            pos = unbox<Vector3>(call(gp, tr, nullptr, "Transform.position"));
        auto* native = object_cast<Camera>(managed::cached_ptr(cam));
        check(depth == w.depth && native && native->orthographic_size == w.size && native->clear_flags == w.clear &&
                  native->culling_mask == w.mask && pos.z == w.z,
              "camera '%s': depth %g, ortho size %g, clear %d, mask 0x%x, z %g", w.name, depth,
              native ? native->orthographic_size : -1.0f, native ? native->clear_flags : -1, native ? native->culling_mask : 0u,
              pos.z);
    }
    std::vector<Il2CppObject*> scripts = find_objects(managed::classes.mono_behaviour, 0, 0);
    if (!scripts.empty()) {
        Il2CppObject* um = scripts[0];
        Il2CppObject* go = get(um, "get_gameObject");
        check(name_of(go) == "Main Camera", "UnityMain is on '%s'", name_of(go).c_str());
        auto* goNative = object_cast<GameObject>(managed::cached_ptr(go));
        check(goNative && goNative->tag == "MainCamera", "'Main Camera' tag: %s", goNative ? goNative->tag.c_str() : "?");
        check(goNative && goNative->components.size() == 4, "'Main Camera' has 4 components (Transform, Camera, AudioListener, UnityMain)");
    }
}

void probe_settings() {
    const assets::Settings& s = assets::settings();
    float fdt = unbox<float>(call(method(engine("Time"), "get_fixedDeltaTime", {}), nullptr, nullptr, "Time.fixedDeltaTime"));
    check(std::fabs(fdt - float(s.fixed_delta_time)) < 1e-9f && std::fabs(fdt - 1.0f / 60) < 1e-6f,
          "Time.fixedDeltaTime = %.9g (TimeManager RationalTime: %.4f Hz)", fdt, 1.0 / fdt);
    float ts = unbox<float>(call(method(engine("Time"), "get_timeScale", {}), nullptr, nullptr, "Time.timeScale"));
    check(ts == s.time_scale, "Time.timeScale = %g", ts);
    int32_t cs = unbox<int32_t>(
        call(method(engine("QualitySettings"), "get_activeColorSpace", {}), nullptr, nullptr, "QualitySettings.activeColorSpace"));
    check(cs == s.active_color_space, "QualitySettings.activeColorSpace = %d (%s)", cs, cs == 1 ? "Linear" : "Gamma");
    std::string pdp = str(call(method(engine("Application"), "get_persistentDataPath", {}), nullptr, nullptr,
                               "Application.persistentDataPath"));
    check(pdp == state.persistent_data_path && pdp.find("/sandbox/") != std::string::npos,
          "Application.persistentDataPath = %s", pdp.c_str());
    int32_t w = unbox<int32_t>(call(method(engine("Screen"), "get_width", {}), nullptr, nullptr, "Screen.width"));
    int32_t h = unbox<int32_t>(call(method(engine("Screen"), "get_height", {}), nullptr, nullptr, "Screen.height"));
    // Unity's rule: Windowed starts at PlayerSettings' default size, full-screen modes at the
    // desktop's (fitted to the work area when the window is shown).
    if (s.fullscreen_mode == 3)
        check(w == s.default_screen_width && h == s.default_screen_height, "Screen = %dx%d (PlayerSettings default)", w, h);
    else
        check(w == state.screen_width && h == state.screen_height && w >= s.default_screen_width / 2,
              "Screen = %dx%d (full-screen mode %d: the desktop's size)", w, h, s.fullscreen_mode);
    info("product '%s' by '%s'; vSyncCount %d (quality '%s'); maximumDeltaTime %g; %zu input axes",
         s.product_name.c_str(), s.company_name.c_str(), s.vsync_count, s.quality_name.c_str(), s.maximum_delta_time,
         s.input_axes.size());
}

void probe_prefs() {
    Il2CppClass* pp = engine("PlayerPrefs");
    const std::string ikey = "radical.probe.int", fkey = "radical.probe.float", skey = "radical probe string";
    const std::string svalue = "Hasta la vista, baby \xc3\xa9 100%";
    int32_t iv = 1234567;
    float fv = 0.1f;
    {
        void* a[2] = {il2cpp::il2cpp_string_new(ikey.c_str()), &iv};
        call(method(pp, "SetInt", {"System.String", "System.Int32"}), nullptr, a, "PlayerPrefs.SetInt");
        void* b[2] = {il2cpp::il2cpp_string_new(fkey.c_str()), &fv};
        call(method(pp, "SetFloat", {"System.String", "System.Single"}), nullptr, b, "PlayerPrefs.SetFloat");
        void* c[2] = {il2cpp::il2cpp_string_new(skey.c_str()), il2cpp::il2cpp_string_new(svalue.c_str())};
        call(method(pp, "SetString", {"System.String", "System.String"}), nullptr, c, "PlayerPrefs.SetString");
        call(method(pp, "Save", {}), nullptr, nullptr, "PlayerPrefs.Save");
    }
    std::FILE* f = std::fopen(state.prefs_path.c_str(), "rb");
    check(f != nullptr, "PlayerPrefs file written: %s", state.prefs_path.c_str());
    if (f) std::fclose(f);
    reload_player_prefs();
    int32_t def = -1;
    float fdef = -1;
    void* gi[2] = {il2cpp::il2cpp_string_new(ikey.c_str()), &def};
    int32_t ri = unbox<int32_t>(call(method(pp, "GetInt", {"System.String", "System.Int32"}), nullptr, gi, "PlayerPrefs.GetInt"));
    check(ri == iv, "after reload: GetInt = %d", ri);
    void* gf[2] = {il2cpp::il2cpp_string_new(fkey.c_str()), &fdef};
    float rf = unbox<float>(call(method(pp, "GetFloat", {"System.String", "System.Single"}), nullptr, gf, "PlayerPrefs.GetFloat"));
    check(rf == fv, "after reload: GetFloat = %.9g (exact)", rf);
    void* gs[2] = {il2cpp::il2cpp_string_new(skey.c_str()), il2cpp::il2cpp_string_new("default")};
    std::string rs = str(call(method(pp, "GetString", {"System.String", "System.String"}), nullptr, gs, "PlayerPrefs.GetString"));
    check(rs == svalue, "after reload: GetString = \"%s\"", rs.c_str());
    void* hk[1] = {il2cpp::il2cpp_string_new(ikey.c_str())};
    bool has = unbox<bool>(call(method(pp, "HasKey", {"System.String"}), nullptr, hk, "PlayerPrefs.HasKey"));
    void* hn[1] = {il2cpp::il2cpp_string_new("radical.probe.missing")};
    bool has_missing = unbox<bool>(call(method(pp, "HasKey", {"System.String"}), nullptr, hn, "PlayerPrefs.HasKey"));
    check(has && !has_missing, "HasKey: set key %d, missing key %d", has, has_missing);
    void* gm[2] = {il2cpp::il2cpp_string_new(fkey.c_str()), &def};
    int32_t mismatch = unbox<int32_t>(call(method(pp, "GetInt", {"System.String", "System.Int32"}), nullptr, gm, "PlayerPrefs.GetInt"));
    check(mismatch == def, "GetInt of a float key -> the default (%d)", mismatch);
}

// Every MonoBehaviour in the data, loaded and its managed fields read.
void probe_fields() {
    for (serialize::SerializedFile* f : assets::db().files()) {
        for (const serialize::ObjectInfo& o : f->objects()) {
            if (o.class_id != 114) continue;
            Object* obj = assets::load(serialize::ObjectHandle{f, &o});
            const assets::FieldReadResult* fr = assets::field_result(obj);
            std::string cls = obj && obj->managed_class ? managed::class_full_name(obj->managed_class) : "?";
            if (!fr) {
                check(false, "%s path id %lld: no field read (%s)", f->name().c_str(), (long long)o.path_id, cls.c_str());
                continue;
            }
            const auto* mb = dynamic_cast<const serialize::unity::MonoBehaviour*>(
                assets::db().get<serialize::unity::MonoBehaviour>(serialize::ObjectHandle{f, &o}));
            size_t size = mb ? mb->raw.size() : 0;
            std::string where = f->name() + " path id " + std::to_string(o.path_id) + " " + cls;
            if (fr->complete)
                check(true, "%s: %zu fields, all %zu bytes consumed: %s", where.c_str(), fr->fields, size, fr->summary.c_str());
            else
                info("%s: stopped after %zu fields at byte %zu of %zu: %s", where.c_str(), fr->fields, fr->consumed, size,
                     fr->error.c_str());
            if (fr->fields) info("  read: %s", fr->summary.c_str());
        }
    }
}

}  // namespace

// The input latch: edges and held state per frame, for keys, mouse and joystick buttons.
static void probe_input() {
    namespace in = radical::input;
    int f = 100000;  // frame numbers no input script uses
    auto latch = [&] { in::begin_frame(f++, 1.0f / 60); };
    auto state = [](int k) {
        return std::string(in::get_key(k) ? "K" : "-") + (in::get_key_down(k) ? "D" : "-") + (in::get_key_up(k) ? "U" : "-");
    };
    const int z = in::keycode_from_enum_name("Z");
    const int j1b0 = in::keycode_from_enum_name("Joystick1Button0");
    const int jb0 = in::keycode_from_enum_name("JoystickButton0");
    const int m0 = in::key::Mouse0;
    in::reset_input_axes();
    latch();
    // Pressed and released between two latches: Down and Up in the same frame, not held.
    in::key_event(z, true);
    in::key_event(z, false);
    latch();
    check(state(z) == "-DU", "key down+up in one frame: %s (want -DU)", state(z).c_str());
    latch();
    check(state(z) == "---", "the frame after: %s (want ---)", state(z).c_str());
    // Held across frames: Down once, then held, then Up once.
    in::key_event(z, true);
    latch();
    check(state(z) == "KD-", "key pressed: %s (want KD-)", state(z).c_str());
    latch();
    check(state(z) == "K--", "key still held: %s (want K--)", state(z).c_str());
    // Released and pressed again between two latches: both edges, still held.
    in::key_event(z, false);
    in::key_event(z, true);
    latch();
    check(state(z) == "KDU", "key up+down in one frame: %s (want KDU)", state(z).c_str());
    in::key_event(z, false);
    latch();
    check(state(z) == "--U", "key released: %s (want --U)", state(z).c_str());
    // Mouse and joystick buttons go through the same edges.
    in::key_event(m0, true);
    in::key_event(m0, false);
    in::joystick_connect(1, "probe pad");
    in::joystick_button(1, 0, true);
    in::joystick_button(1, 0, false);
    latch();
    check(in::get_mouse_button_down(0) && in::get_mouse_button_up(0) && !in::get_mouse_button(0),
          "mouse button down+up in one frame: %s", state(m0).c_str());
    check(state(j1b0) == "-DU" && state(jb0) == "-DU", "joystick button down+up in one frame: %s / any %s",
          state(j1b0).c_str(), state(jb0).c_str());
    // Focus loss releases held keys with an Up edge.
    in::key_event(z, true);
    latch();
    in::release_all();
    latch();
    check(state(z) == "--U", "release_all: %s (want --U)", state(z).c_str());
    in::joystick_connect(1, "");
    // The window's message path: WM_KEYDOWN/WM_KEYUP for VK_ESCAPE posted to the (hidden)
    // window go through window_proc, the input hook and the virtual-key map, like a real press.
    const int esc = in::keycode_from_enum_name("Escape");
    if (gfx::device() && gfx::native_window()) {
        bool posted = in::post_key_message(esc, true) && in::post_key_message(esc, false);
        latch();
        check(posted && state(esc) == "-DU", "VK_ESCAPE down+up through the window: %s (want -DU)", state(esc).c_str());
        in::post_key_message(esc, true);
        latch();
        check(state(esc) == "KD-", "VK_ESCAPE held through the window: %s (want KD-)", state(esc).c_str());
        in::post_key_message(esc, false);
        latch();
        check(state(esc) == "--U", "VK_ESCAPE released through the window: %s (want --U)", state(esc).c_str());
        const int rshift = in::keycode_from_enum_name("RightShift"), kenter = in::keycode_from_enum_name("KeypadEnter");
        in::post_key_message(rshift, true);
        in::post_key_message(kenter, true);
        latch();
        check(state(rshift) == "KD-" && state(kenter) == "KD-" && !in::get_key(in::keycode_from_enum_name("LeftShift")) &&
                  !in::get_key(in::keycode_from_enum_name("Return")),
              "RightShift and KeypadEnter through the window keep their side: %s %s", state(rshift).c_str(),
              state(kenter).c_str());
        in::post_key_message(rshift, false);
        in::post_key_message(kenter, false);
    } else {
        check(false, "no window for the message-path input checks");
    }
    in::reset_input_axes();
    latch();
}


// The TEST-ONLY call harness's guards (test_calls.h): its allowlist and its sandbox check.
void probe_testcalls() {
    using namespace test_calls;
    const std::string ss = "com.bitmapbureau.terminator.savedata.SaveStats";
    check(allowlist_problem(ss, "saveStats", "").empty(), "allowlist: SaveStats.saveStats() allowed");
    check(allowlist_problem(ss, "setHighestRankThisLevel", "iiib").empty(),
          "allowlist: SaveStats.setHighestRankThisLevel(int, int, int, bool) allowed");
    check(allowlist_problem(ss, "setCheatsUnlocked", "bb").empty(), "allowlist: SaveStats.setCheatsUnlocked(bool, bool) allowed");
    check(!allowlist_problem(ss, "setHighestRankThisLevel", "iii").empty(), "allowlist: a different signature refused");
    check(!allowlist_problem(ss, "initStats", "").empty(), "allowlist: SaveStats.initStats refused");
    check(!allowlist_problem("UnityEngine.Application", "Quit", "").empty(), "allowlist: Application.Quit refused");
    check(!allowlist_problem("System.IO.Directory", "Delete", "").empty(), "allowlist: System.IO.Directory.Delete refused");
    const std::string w = "C:/radical-probe/work", sb = w + "/sandbox", prefs = sb + "/PlayerPrefs/Co/Product.txt";
    check(sandbox_problem(w, sb, sb + "/Co/Product", prefs, sb + "/temp").empty(), "sandbox: paths inside <work>/sandbox accepted");
    check(!sandbox_problem(w, sb, "C:/Users/someone/AppData/LocalLow/Co/Product", prefs, sb + "/temp").empty(),
          "sandbox: persistentDataPath outside the sandbox refused");
    check(!sandbox_problem(w, sb, sb + "/../../elsewhere", prefs, sb + "/temp").empty(), "sandbox: a '..' escape refused");
    check(!sandbox_problem(w, sb, w + "/sandbox2/Co/Product", prefs, sb + "/temp").empty(),
          "sandbox: a sibling whose name starts with the sandbox's refused");
    check(!sandbox_problem(w, "C:/elsewhere/sandbox", "C:/elsewhere/sandbox/Co/Product", "C:/elsewhere/sandbox/p.txt",
                           "C:/elsewhere/sandbox/temp")
               .empty(),
          "sandbox: a sandbox outside --work refused");
    check(!sandbox_problem(w, sb, sb + "/Co/Product", prefs, "D:/temp").empty(), "sandbox: temporaryCachePath outside refused");
    // This run's own paths, as the host set them.
    check(path_inside(state.persistent_data_path, state.temporary_cache_path + "/..") &&
              path_inside(state.prefs_path, state.temporary_cache_path + "/.."),
          "sandbox: this run's persistentDataPath and PlayerPrefs share the temp cache's sandbox");
}

int run_probes(const std::string& names) {
    const std::pair<const char*, std::function<void()>> all[] = {
        {"scene", probe_scene}, {"find", probe_find}, {"resources", probe_resources},
        {"settings", probe_settings}, {"prefs", probe_prefs}, {"fields", probe_fields}, {"input", probe_input},
        {"testcalls", probe_testcalls}};
    std::vector<std::string> wanted;
    std::stringstream ss(names);
    for (std::string n; std::getline(ss, n, ',');) wanted.push_back(n);
    for (const auto& p : all) {
        bool run = false;
        for (const std::string& w : wanted) run |= w == "all" || w == p.first;
        if (!run) continue;
        RLOG("probe", "--- %s", p.first);
        report::note_probe(std::string("--- ") + p.first);
        p.second();
    }
    for (const std::string& w : wanted) {
        bool known = w == "all";
        for (const auto& p : all) known |= w == p.first;
        if (!known) check(false, "unknown probe '%s'", w.c_str());
    }
    RLOG("probe", "%d passed, %d failed", g_pass, g_fail);
    report::note_probe(std::to_string(g_pass) + " passed, " + std::to_string(g_fail) + " failed");
    return g_fail ? 1 : 0;
}

}  // namespace radical::player

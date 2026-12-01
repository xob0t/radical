#include "player/player.h"

#include <algorithm>
#include <cstring>
#include <map>

#include "assets/assets.h"
#include "assets/scene.h"
#include "assets/settings.h"
#include "audio/audio.h"
#include "core/log.h"
#include "core/profile.h"
#include "core/platform.h"
#include "gfx/device.h"
#include "input/input.h"
#include "player/report.h"
#include "player/screen.h"
#include "player/stats.h"
#include "player/test_calls.h"
#include "player/timing.h"
#include "render/renderer.h"
#include "scripting/gc.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

namespace radical::player {

State state;

namespace {

// Script messages, looked up once per class. Walks the class and its parents up to (not
// including) UnityEngine.MonoBehaviour, most derived first, so overrides win.
struct Messages {
    const MethodInfo* awake = nullptr;
    const MethodInfo* on_enable = nullptr;
    const MethodInfo* start = nullptr;
    const MethodInfo* fixed_update = nullptr;
    const MethodInfo* update = nullptr;
    const MethodInfo* late_update = nullptr;
    const MethodInfo* on_pre_render = nullptr;
    const MethodInfo* on_render_object = nullptr;
    const MethodInfo* on_post_render = nullptr;
    const MethodInfo* on_render_image = nullptr;
    const MethodInfo* on_application_focus = nullptr;
    const MethodInfo* on_application_pause = nullptr;
};

std::map<Il2CppClass*, Messages> g_messages;

const MethodInfo* find_message(Il2CppClass* klass, const char* name, uint32_t argc) {
    for (Il2CppClass* k = klass; k && k != managed::classes.mono_behaviour; k = il2cpp::il2cpp_class_get_parent(k)) {
        void* iter = nullptr;
        while (const MethodInfo* m = il2cpp::il2cpp_class_get_methods(k, &iter)) {
            if (il2cpp::il2cpp_method_get_param_count(m) == argc && il2cpp::il2cpp_method_is_instance(m) &&
                std::strcmp(il2cpp::il2cpp_method_get_name(m), name) == 0)
                return m;
        }
    }
    return nullptr;
}

const Messages& messages_of(Il2CppClass* klass) {
    auto it = g_messages.find(klass);
    if (it != g_messages.end()) return it->second;
    Messages m;
    m.awake = find_message(klass, "Awake", 0);
    m.on_enable = find_message(klass, "OnEnable", 0);
    m.start = find_message(klass, "Start", 0);
    m.fixed_update = find_message(klass, "FixedUpdate", 0);
    m.update = find_message(klass, "Update", 0);
    m.late_update = find_message(klass, "LateUpdate", 0);
    m.on_pre_render = find_message(klass, "OnPreRender", 0);
    m.on_render_object = find_message(klass, "OnRenderObject", 0);
    m.on_post_render = find_message(klass, "OnPostRender", 0);
    m.on_render_image = find_message(klass, "OnRenderImage", 2);
    m.on_application_focus = find_message(klass, "OnApplicationFocus", 1);
    m.on_application_pause = find_message(klass, "OnApplicationPause", 1);
    std::string found;
    const std::pair<const char*, const MethodInfo*> all[] = {
        {"Awake", m.awake}, {"OnEnable", m.on_enable}, {"Start", m.start}, {"FixedUpdate", m.fixed_update},
        {"Update", m.update}, {"LateUpdate", m.late_update}, {"OnPreRender", m.on_pre_render},
        {"OnRenderObject", m.on_render_object}, {"OnPostRender", m.on_post_render},
        {"OnRenderImage", m.on_render_image}, {"OnApplicationFocus", m.on_application_focus},
        {"OnApplicationPause", m.on_application_pause}};
    for (auto& p : all)
        if (p.second) found += std::string(found.empty() ? "" : " ") + p.first;
    RLOG("player", "messages of %s: %s", managed::class_full_name(klass).c_str(), found.empty() ? "(none)" : found.c_str());
    return g_messages.emplace(klass, m).first->second;
}

std::vector<MonoBehaviour*> scripts() {
    std::vector<MonoBehaviour*> out = objects_of_class<MonoBehaviour>(ClassID::MonoBehaviour);
    std::sort(out.begin(), out.end(), [](const MonoBehaviour* a, const MonoBehaviour* b) { return a->creation < b->creation; });
    return out;
}

bool active_and_enabled(MonoBehaviour* mb) {
    return mb->enabled && mb->game_object && active_in_hierarchy(mb->game_object);
}

// Sends one message. Returns false if the script threw.
bool send(MonoBehaviour* mb, const MethodInfo* method, const char* message, void** args = nullptr) {
    if (!method) return true;
    Il2CppObject* self = managed::wrapper_of(mb);
    if (!self) return true;
    std::string what = managed::class_full_name(mb->managed_class) + "." + message;
    std::string phase_before = icalls::current_phase();
    report::note_message_begin(what);
    bool ok = managed::invoke(method, self, args, what.c_str());
    report::note_message(what, ok);
    icalls::set_phase(phase_before);
    return ok;
}

void awake_and_enable(MonoBehaviour* mb) {
    const Messages& m = messages_of(mb->managed_class);
    if (!active_in_hierarchy(mb->game_object)) return;
    // Restores the phase afterwards: AddComponent from inside another message lands here.
    struct PhaseGuard {
        std::string saved = icalls::current_phase();
        ~PhaseGuard() { icalls::set_phase(saved); }
    } guard;
    if (!mb->did_awake) {
        mb->did_awake = true;
        icalls::set_phase(managed::class_full_name(mb->managed_class) + ".Awake");
        send(mb, m.awake, "Awake");
    }
    if (mb->enabled) {
        icalls::set_phase(managed::class_full_name(mb->managed_class) + ".OnEnable");
        send(mb, m.on_enable, "OnEnable");
        if (!mb->did_start) mb->start_pending = true;
    }
}

void run_pending_starts(const std::string& where) {
    // Starting a script can add more scripts; their Start also runs in this pass, like Unity's
    // delayed-start pass picks up behaviours added during it.
    for (bool again = true; again;) {
        again = false;
        for (MonoBehaviour* mb : scripts()) {
            if (!mb->start_pending || !active_and_enabled(mb)) continue;
            mb->start_pending = false;
            mb->did_start = true;
            icalls::set_phase(where + " " + managed::class_full_name(mb->managed_class) + ".Start");
            send(mb, messages_of(mb->managed_class).start, "Start");
            again = true;
            break;
        }
    }
}

void send_all(const MethodInfo* Messages::*which, const char* message, const std::string& where) {
    for (MonoBehaviour* mb : scripts()) {
        if (!active_and_enabled(mb) || !mb->did_start) continue;
        const MethodInfo* method = messages_of(mb->managed_class).*which;
        if (!method) continue;
        icalls::set_phase(where + " " + message);
        send(mb, method, message);
    }
}

void render_cameras(const std::string& where) {
    // Rendering is runtime/render's (render::render_frame): cameras that render into a texture
    // first, then the rest, each group by depth. Per camera it calls back here for Unity's
    // messages, in Unity's order: OnPreRender, (scene), OnRenderObject on every script,
    // OnPostRender, then the OnRenderImage chain; camera messages go to scripts on the camera's
    // GameObject.
    std::vector<Camera*> cams;
    for (Camera* c : cameras())
        if (c->enabled && c->game_object && c->game_object->active) cams.push_back(c);
    auto on_camera = [](Camera* cam) {
        std::vector<MonoBehaviour*> out;
        for (Component* c : cam->game_object->components)
            if (c->class_id == ClassID::MonoBehaviour) {
                auto* mb = static_cast<MonoBehaviour*>(c);
                if (active_and_enabled(mb) && mb->did_start) out.push_back(mb);
            }
        return out;
    };
    auto label = [&](Camera* cam) { return where + " camera '" + cam->game_object->name + "'"; };
    render::CameraHooks hooks;
    hooks.pre_render = [&](Camera* cam) {
        for (MonoBehaviour* mb : on_camera(cam)) {
            icalls::set_phase(label(cam) + " OnPreRender");
            send(mb, messages_of(mb->managed_class).on_pre_render, "OnPreRender");
        }
    };
    hooks.render_object = [&](Camera* cam) { send_all(&Messages::on_render_object, "OnRenderObject", label(cam)); };
    hooks.post_render = [&](Camera* cam) {
        for (MonoBehaviour* mb : on_camera(cam)) {
            icalls::set_phase(label(cam) + " OnPostRender");
            send(mb, messages_of(mb->managed_class).on_post_render, "OnPostRender");
        }
    };
    hooks.image_effect_count = [&](Camera* cam) {
        int n = 0;
        for (MonoBehaviour* mb : on_camera(cam))
            if (messages_of(mb->managed_class).on_render_image) n++;
        return n;
    };
    hooks.image_effect = [&](Camera* cam, int index, render::RenderTexture* src, render::RenderTexture* dst) {
        int n = 0;
        for (MonoBehaviour* mb : on_camera(cam)) {
            const MethodInfo* m = messages_of(mb->managed_class).on_render_image;
            if (!m || n++ != index) continue;
            // Destination null: the screen.
            void* args[2] = {managed::wrapper_of(src), managed::wrapper_of(dst)};
            icalls::set_phase(label(cam) + " OnRenderImage");
            send(mb, m, "OnRenderImage", args);
        }
    };
    render::render_frame(cams, hooks, where);
}

void probe_progress(const std::string& when) { report::probe(when); }

// OnApplicationFocus / OnApplicationPause to every active script, as the player's message pump
// sends them between frames.
void send_bool_message(const MethodInfo* Messages::*which, const char* message, bool value, const std::string& where) {
    for (MonoBehaviour* mb : scripts()) {
        const MethodInfo* m = messages_of(mb->managed_class).*which;
        if (!m || !active_and_enabled(mb)) continue;
        void* args[1] = {&value};
        icalls::set_phase(where + " " + message);
        send(mb, m, message, args);
    }
}

// Focus changes, in Unity's order: losing focus sends OnApplicationFocus(false) and then, when
// the player doesn't run in the background, OnApplicationPause(true); getting it back sends
// OnApplicationPause(false) and then OnApplicationFocus(true). The first frame sends
// OnApplicationFocus(true) once the app has focus (at once with a hidden window).
bool runs_in_background();
bool g_focus_sent = false, g_has_focus = false;
void deliver_focus(const std::string& where) {
    bool focused = screen::focused();
    if (!g_focus_sent && !focused) return;  // not focused yet at start: nothing to send
    if (g_focus_sent && focused == g_has_focus) return;
    bool first = !g_focus_sent;
    bool pauses = !runs_in_background();
    g_focus_sent = true;
    g_has_focus = focused;
    if (!first) RLOG("player", "%s: application %s focus", where.c_str(), focused ? "got" : "lost");
    if (!focused) {
        send_bool_message(&Messages::on_application_focus, "OnApplicationFocus", false, where);
        if (pauses) send_bool_message(&Messages::on_application_pause, "OnApplicationPause", true, where);
    } else {
        if (pauses && !first) send_bool_message(&Messages::on_application_pause, "OnApplicationPause", false, where);
        send_bool_message(&Messages::on_application_focus, "OnApplicationFocus", true, where);
    }
}

// PlayerSettings.runInBackground; RADICAL_RUN_IN_BACKGROUND=0|1 overrides it for tests.
bool runs_in_background() {
    static const int forced = [] {
        const char* e = std::getenv("RADICAL_RUN_IN_BACKGROUND");
        return e && (*e == '0' || *e == '1') ? *e - '0' : -1;
    }();
    if (forced >= 0) return forced == 1;
    return assets::is_open() && assets::settings().run_in_background;
}

// Focus is lost and the player doesn't run in the background.
bool suspended() { return g_focus_sent && !g_has_focus && !runs_in_background(); }

// Pumps devices until the app has focus again.
enum class Resume { Resumed, WindowClosed, Stuck };
// Stuck: nothing can give focus back (a hidden window and no later `focus 1` in the input
// script); the run stops with exit code 1.
Resume wait_while_suspended(int next_frame) {
    RLOG("player", "suspended before frame %d: focus lost and runInBackground is off", next_frame);
    double since = state.realtime_since_startup();
    while (!screen::focused()) {
        input::poll_suspended(next_frame);
        if (gfx::Device* dev = gfx::existing_device(); dev && !dev->pump_events()) {
            state.quit_requested = true;
            RLOG("player", "window closed while suspended");
            return Resume::WindowClosed;
        }
        if (screen::focused()) break;
        if (!screen::real_focus_matters()) {
            RERROR("player", "suspended with a window that never takes focus and no later 'focus 1' in the input "
                             "script: stopping the run (exit code 1)");
            return Resume::Stuck;
        }
        platform::wait_for_events(50);
    }
    timing::resume();
    RLOG("player", "resumed after %.2f s suspended", state.realtime_since_startup() - since);
    return Resume::Resumed;
}

bool window_closed() {
    gfx::Device* dev = gfx::existing_device();
    return dev && !dev->pump_events();
}

}  // namespace

bool active_in_hierarchy(const GameObject* go) {
    if (!go) return false;
    for (Transform* t = go->transform(); t; t = t->parent)
        if (!t->game_object || !t->game_object->active) return false;
    return go->active;
}

void apply_settings() {
    if (!assets::is_open()) return;
    const assets::Settings& s = assets::settings();
    if (s.fixed_delta_time >= 0.0001) state.fixed_delta_time = float(s.fixed_delta_time);
    state.maximum_delta_time = s.maximum_delta_time;
    state.time_scale = s.time_scale;
    state.vsync_count = s.vsync_count;
    state.active_color_space = s.active_color_space;
    state.screen_width = s.default_screen_width;
    state.screen_height = s.default_screen_height;
    state.company_name = s.company_name;
    state.product_name = s.product_name;
}

double State::realtime_since_startup() const { return timing::realtime_since_startup(); }

int present_interval() { return timing::present_interval(); }

GameObject* create_game_object(const std::string& name, Il2CppObject* managed_self) {
    auto* go = new GameObject();
    go->name = name;
    go->managed_class = managed::classes.game_object;
    auto* t = new Transform();
    t->managed_class = managed::classes.transform;
    go->add_component(t);
    if (managed_self) managed::bind_wrapper(go, managed_self);
    return go;
}

MonoBehaviour* create_script(GameObject* go, Il2CppClass* script_class) {
    auto* mb = new MonoBehaviour();
    go->add_component(mb);
    // Unity constructs script wrappers (field initialisers run), unlike wrappers of engine objects.
    Il2CppObject* obj = il2cpp::il2cpp_object_new(script_class);
    managed::bind_wrapper(mb, obj);
    if (const MethodInfo* ctor = il2cpp::il2cpp_class_get_method_from_name(script_class, ".ctor", 0)) {
        std::string what = managed::class_full_name(script_class) + "..ctor";
        std::string phase_before = icalls::current_phase();
        icalls::set_phase(what);
        report::note_message_begin(what);
        bool ok = managed::invoke(ctor, obj, nullptr, what.c_str());
        report::note_message(what, ok);
        icalls::set_phase(phase_before);
    }
    return mb;
}

std::map<std::string, ComponentMaker>& component_makers() {
    static std::map<std::string, ComponentMaker> makers;
    return makers;
}

void register_component_maker(const char* class_full_name, ComponentMaker make) {
    component_makers()[class_full_name] = make;
}

Component* add_component(GameObject* go, Il2CppClass* klass) {
    if (!go || !klass || !managed::is_subclass(klass, managed::classes.component)) return nullptr;
    if (managed::is_subclass(klass, managed::classes.mono_behaviour)) {
        MonoBehaviour* mb = create_script(go, klass);
        awake_and_enable(mb);
        return mb;
    }
    Component* c = nullptr;
    if (klass == managed::classes.camera) {
        c = new Camera();
    } else if (klass == managed::classes.transform) {
        return go->transform();  // a GameObject has exactly one Transform
    } else if (auto it = component_makers().find(managed::class_full_name(klass)); it != component_makers().end()) {
        c = it->second();
    } else {
        auto* p = new Placeholder();
        p->component = true;
        c = p;
        static std::map<Il2CppClass*, int> logged;
        if (logged[klass]++ == 0)
            RLOG("player", "AddComponent<%s> on '%s': placeholder native component (logged once per class)",
                 managed::class_full_name(klass).c_str(), go->name.c_str());
    }
    c->managed_class = klass;
    go->add_component(c);
    return c;
}

Component* get_component(GameObject* go, Il2CppClass* klass) {
    if (!go || !klass) return nullptr;
    for (Component* c : go->components)
        if (c->managed_class && managed::is_subclass(c->managed_class, klass)) return c;
    return nullptr;
}

std::vector<Camera*> cameras() {
    std::vector<Camera*> out = objects_of_class<Camera>(ClassID::Camera);
    std::sort(out.begin(), out.end(), [](const Camera* a, const Camera* b) { return a->creation < b->creation; });
    return out;
}

// What Unity's player runs in managed code after il2cpp_init and before loading the first scene.
void engine_managed_init() {
    struct Call {
        const char* ns;
        const char* klass;
        const char* method;
    };
    const Call calls[] = {
        {"UnityEngine", "ClassLibraryInitializer", "Init"},
        {"UnityEngine", "UnitySynchronizationContext", "InitializeSynchronizationContext"},
    };
    for (const Call& c : calls) {
        Il2CppClass* k = managed::find_class("UnityEngine.CoreModule.dll", c.ns, c.klass);
        const MethodInfo* m = k ? il2cpp::il2cpp_class_get_method_from_name(k, c.method, 0) : nullptr;
        if (!m) {
            RWARN("player", "engine init %s.%s.%s not found", c.ns, c.klass, c.method);
            continue;
        }
        std::string what = std::string(c.klass) + "." + c.method;
        icalls::set_phase("engine init " + what);
        managed::invoke(m, nullptr, nullptr, what.c_str());
    }
}

int run(const Options& options) {
    timing::init();
    // The per-frame record goes beside the icall report (stats.h).
    if (!options.report_path.empty()) {
        const size_t slash = options.report_path.find_last_of("/\\");
        stats::set_frames_file((slash == std::string::npos ? std::string() : options.report_path.substr(0, slash + 1)) +
                               "frames.tsv");
    }
    apply_settings();
    screen::init();
    input::init();
    if (input::script_failed()) {
        RERROR("player", "RADICAL_INPUT_SCRIPT has errors (see above): not running");
        report::write(options.report_path);
        return 2;
    }
    test_calls::init(options.work_dir, options.sandbox_dir);
    if (test_calls::failed()) {
        RERROR("player", "RADICAL_TEST_CALLS has errors (see above): not running");
        report::write(options.report_path);
        return 2;
    }

    // Scene load: every object is created first, then Awake and OnEnable per script.
    icalls::set_phase("scene load");
    std::vector<MonoBehaviour*> scene_scripts;
    if (options.hand_built_scene || !assets::is_open()) {
        if (!options.hand_built_scene) RWARN("player", "no game data open: using the hand-built level0");
        std::vector<GameObject*> scene = build_level0_by_hand();
        for (GameObject* go : scene)
            for (Component* c : go->components)
                if (c->class_id == ClassID::MonoBehaviour) scene_scripts.push_back(static_cast<MonoBehaviour*>(c));
    } else {
        assets::LoadedScene scene;
        bool loaded;
        {
            profile::Scope timed(profile::counter("player: first scene load"));
            loaded = assets::load_scene(0, scene);
        }
        if (!loaded) {
            RERROR("player", "cannot load the first scene");
            report::write(options.report_path);
            return 1;
        }
        scene_scripts = scene.scripts;
    }
    if (!options.probe.empty()) {
        // Test mode: exercise engine APIs through the managed wrappers instead of running the game.
        icalls::set_phase("probe " + options.probe);
        int rc = run_probes(options.probe);
        icalls::set_phase("shutdown");
        report::write(options.report_path);
        return rc;
    }
    {
        profile::Scope timed(profile::counter("player: Awake and OnEnable"));
        for (MonoBehaviour* mb : scene_scripts) awake_and_enable(mb);
    }
    probe_progress("after scene Awake/OnEnable");

    double next_fixed_time = 0;  // the first fixed step runs at time 0, before the first Update
    // options.frames <= 0: no limit; the run ends when the game quits or the window is closed.
    const bool limited = options.frames > 0;
    int rc = 0;
    int last_frame = -1;
    for (int frame = 0; !limited || frame < options.frames; frame++) {
        // Frame start: last frame's Screen changes, the frame's time, then input latched once
        // for the whole frame (FixedUpdate and Update see the same keys).
        icalls::trace_frame(frame);
        screen::begin_frame();
        timing::begin_frame(frame);
        stats::frame_begin(frame);
        std::string where = "frame " + std::to_string(frame);
        input::begin_frame(frame, state.unscaled_delta_time);
        test_calls::run_frame(frame);  // TEST-ONLY, off unless RADICAL_TEST_CALLS is set

        {
            static profile::Counter* const starts = profile::counter("player: Start");
            profile::Scope timed(starts);
            run_pending_starts(where);
        }
        if (frame == 0) probe_progress("after Start");
        deliver_focus(where);

        // Unity's catch-up loop: fixed steps until fixed time reaches game time. deltaTime is
        // already capped by maximumDeltaTime, which bounds the steps per frame. A step exactly at
        // game time runs only while time moves: with timeScale 0 from the start (set in Awake)
        // no step runs at time 0. fixedDeltaTime stays >= 0.0001 (its setter), so this ends.
        auto step_due = [&] {
            if (!(state.fixed_delta_time > 0)) return false;
            if (next_fixed_time < state.time - 1e-9) return true;
            return next_fixed_time <= state.time + 1e-9 && state.time_scale > 0;
        };
        state.in_fixed_update = true;
        int steps = 0;
        static profile::Counter* const fixed_updates = profile::counter("player: FixedUpdate");
        static profile::Counter* const updates = profile::counter("player: Update and LateUpdate");
        static profile::Counter* const rendering = profile::counter("player: render");
        static profile::Counter* const audio_frame = profile::counter("player: audio frame end");
        while (step_due()) {
            state.fixed_time = next_fixed_time;
            next_fixed_time += state.fixed_delta_time;
            profile::Scope timed(fixed_updates);
            send_all(&Messages::fixed_update, "FixedUpdate", steps ? where + " step " + std::to_string(steps) : where);
            steps++;
            state.fixed_steps++;
        }
        state.in_fixed_update = false;
        {
            profile::Scope timed(updates);
            send_all(&Messages::update, "Update", where);
            send_all(&Messages::late_update, "LateUpdate", where);
        }
        {
            profile::Scope timed(rendering);
            render_cameras(where);
        }
        {
            profile::Scope timed(audio_frame);
            audio::end_frame(state.unscaled_delta_time);
        }
        managed::end_frame();  // drain retired wrapper GC handles from prior frames before the GC slice
        gc::frame_slice();  // the incremental GC's slice between frames, in the frame's work (scripting/gc.h)
        stats::trim();  // part of the frame's work: it may wait for the GPU
        stats::frame_end(frame, timing::frame_work_seconds());
        timing::end_frame();
        report::note_frame(frame);
        last_frame = frame;
        if (frame == 0 || (limited && frame + 1 == options.frames)) probe_progress(where + " end");
        if (window_closed()) {
            // Closing the window ends the run even with --ignore-quit.
            RLOG("player", "window closed: stopping after frame %d", frame);
            break;
        }
        if (state.quit_requested && !options.ignore_quit) {
            RLOG("player", "Application.Quit was called: stopping after frame %d, as Unity would", frame);
            break;
        }
        if (suspended()) {
            // Focus lost with runInBackground off: Unity's player gives the frame that follows
            // OnApplicationPause(true) (this one), then stops simulating and rendering and only
            // pumps messages until focus comes back.
            Resume r = wait_while_suspended(frame + 1);
            if (r == Resume::Stuck) rc = 1;
            if (r != Resume::Resumed) break;
        }
    }
    // Without a frame limit (or stopped early), the last frame's progress line is written here.
    if (last_frame > 0 && !(limited && last_frame + 1 == options.frames))
        probe_progress("frame " + std::to_string(last_frame) + " end");
    icalls::set_phase("shutdown");
    managed::flush_retired_handles();
    save_player_prefs();
    audio::shutdown();
    stats::run_end();
    probe_progress("end of run");
    report::write(options.report_path);
    return rc;
}

}  // namespace radical::player

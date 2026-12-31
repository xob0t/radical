// Headless tests of the Animator (animation/animator.cpp), linked against the whole runtime with no managed runtime
// loaded. Controllers and clips are built in memory in Unity's runtime form (animation/data.h):
// - a trigger fires its transition once and is consumed by it;
// - an exit-time transition with a fixed duration blends back, and write-defaults restores what the old state drove;
// - a sprite swap through pptrCurveMapping follows the clip's time, looping;
// - an AnimationEvent fires exactly once per crossing, across loop wraps and large steps;
// - 1D and freeform 2D blend trees weigh their clips by the parameters;
// - a root position curve becomes motion (deltaPosition, velocity) when applyRootMotion is set;
// - a layer at weight 0 changes nothing; an override controller on the playing controller keeps the state;
// - transition interruption: Any State under interruption source None, ordered "Current State then Next State";
// - a trigger two layers test fires in both; Entry's conditional transitions at start-up;
// - a non-looping state's exit time is reached once; events at a destination's start and in a blend's last step;
// - lifetime: a write that replaces the controller mid-update (as OnEnable may) and a nested Update;
// - Timeline: a director's pose on an Animator without a controller (weights, gaps back to the default, override
//   layers, release), over a controller (which doesn't run meanwhile: no state change, no events), applied at once
//   (Evaluate), a track in a gap leaving the tracks before it, a destroyed director's pose released;
// - Timeline clip timing: extrapolation and its weights, the held last frame, infinite clips, authored mix curves.
#include <cfloat>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
// Declared here, not through <windows.h>, whose near/far macros would clash with this file's near().
extern "C" __declspec(dllimport) int __stdcall QueryThreadCycleTime(void* thread, unsigned long long* cycles);
extern "C" __declspec(dllimport) void* __stdcall GetCurrentThread(void);
#else
#include <ctime>
#endif

#include "animation/animation.h"
#include "core/animation_curve.h"
#include "core/det_math.h"
#include "core/unity_math.h"
#include "render/visibility.h"
#include "animation/data.h"
#include "animation/humanoid.h"
#include "animation/animator_internal.h"
#include "animation/objects.h"
#include "animation/legacy.h"
#include "animation/timeline.h"
#include "assets/asset_objects.h"
#include "assets/assets.h"
#include "assets/settings.h"
#include "audio/audio.h"
#include "audio/clip.h"
#include "audio/mixer.h"
#include "core/object.h"
#include "particles/particles.h"
#include "physics2d/physics2d.h"
#ifdef RADICAL_PHYSICS3D
#include "physics3d/rigidbody.h"
#endif
#include "player/player.h"
#include "player/player_test_hooks.h"
#include "render/camera.h"
#include "render/lighting.h"
#include "render/objects.h"
#include "render/line.h"
#include "render/renderer.h"
#include "render/sprite.h"
#include "render/tilemap.h"
#include "render/ui.h"
#include "render/visibility.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"
#include "serialize/asset_db.h"
#include "serialize/program.h"
#include "test_env.h"
#include "test_runner.h"

using namespace radical;

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

bool near(float a, float b, float eps = 1e-3f) { return std::fabs(a - b) <= eps; }

int g_events = 0;
std::string g_last_event;
std::map<std::string, int> g_event_counts;
GameObject* g_log_target = nullptr;
std::vector<std::string> g_event_log;
void on_event(GameObject* go, const anim::Event& e) {
    g_events++;
    g_last_event = e.function;
    g_event_counts[e.function]++;
    if (g_log_target && go == g_log_target) g_event_log.push_back(e.function);
}

uint32_t h(const char* s) { return anim::crc32(std::string(s)); }

// One streamed curve's keys (time, value), stepped or linear between them.
void add_streamed_curve(anim::ClipData& d, const std::vector<std::pair<float, float>>& keys, bool linear) {
    const uint32_t curve = uint32_t(d.seg_begin.empty() ? 0 : d.seg_begin.size() - 1);
    if (d.seg_begin.empty()) d.seg_begin.push_back(0);
    d.segs.push_back({-FLT_MAX, 0, 0, 0, keys.front().second});
    for (size_t i = 0; i < keys.size(); i++) {
        float slope = 0;
        if (linear && i + 1 < keys.size())
            slope = (keys[i + 1].second - keys[i].second) / (keys[i + 1].first - keys[i].first);
        d.segs.push_back({keys[i].first, 0, 0, slope, keys[i].second});
    }
    d.seg_begin.push_back(uint32_t(d.segs.size()));
    d.streamed_count = curve + 1;
}

AnimationClip* make_clip(const char* name, float length, bool loop, std::shared_ptr<anim::ClipData> d) {
    auto* c = new AnimationClip();
    c->name = name;
    c->length = length;
    c->loop_time = loop;
    d->start = 0;
    d->stop = length;
    d->loop_time = loop;
    c->data = std::move(d);
    return c;
}

anim::State state(const char* name, uint32_t clip_index) {
    anim::State s;
    s.name_hash = h(name);
    s.full_path_hash = h((std::string("Base Layer.") + name).c_str());
    s.blend_tree_index = {0};
    anim::BlendTree t;
    anim::BlendNode leaf;
    leaf.clip_index = clip_index;
    t.nodes.push_back(leaf);
    s.blend_trees.push_back(t);
    return s;
}

GameObject* make_go(const char* name, Transform* parent) {
    auto* go = new GameObject();
    go->name = name;
    auto* t = new Transform();
    go->add_component(t);
    if (parent) t->set_parent(parent, false);
    return go;
}

void step(int frames, float dt) {
    for (int i = 0; i < frames; i++) anim::update(dt, dt, 1.0f);
}

// This thread's own CPU time, in arbitrary units (TSC cycles on Windows, ns elsewhere): unlike wall time it doesn't
// count the time the thread is descheduled, so a perf guard on it holds on a loaded machine. 0 if unavailable.
uint64_t thread_cpu_ticks() {
#ifdef _WIN32
    unsigned long long cycles = 0;
    return QueryThreadCycleTime(GetCurrentThread(), &cycles) ? uint64_t(cycles) : 0;
#elif defined(CLOCK_THREAD_CPUTIME_ID)
    timespec ts{};
    return clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0 ? uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec)
                                                            : 0;
#else
    return 0;
#endif
}

// A clip that drives nothing, with events (time in seconds, function).
AnimationClip* event_clip(const char* name, float length, bool loop,
                          const std::vector<std::pair<float, const char*>>& events) {
    auto d = std::make_shared<anim::ClipData>();
    for (const auto& ev : events) {
        anim::Event e;
        e.time = ev.first;
        e.function = ev.second;
        e.message_options = 1;
        d->events.push_back(e);
    }
    return make_clip(name, length, loop, d);
}

anim::Parameter param(const char* name, uint32_t type) {
    anim::Parameter p;
    p.hash = h(name);
    p.type = type;
    return p;
}

anim::Condition when(const char* name) { return {anim::kIf, h(name), 0, 0}; }

anim::Transition go_to(uint32_t dest, std::vector<anim::Condition> conds, float duration = 0) {
    anim::Transition t;
    t.destination = dest;
    t.conditions = std::move(conds);
    t.duration = duration;
    t.fixed_duration = true;
    return t;
}

RuntimeAnimatorController* make_ctrl(std::vector<AnimationClip*> clips, std::vector<anim::Parameter> params,
                                     std::vector<anim::StateMachine> machines, std::vector<anim::Layer> layers) {
    auto* c = new RuntimeAnimatorController(ClassID::AnimatorController);
    c->clips = std::move(clips);
    auto d = std::make_shared<anim::ControllerData>();
    d->parameters = std::move(params);
    d->state_machines = std::move(machines);
    d->layers = std::move(layers);
    c->data = std::move(d);
    return c;
}

Animator* make_animator(const char* name, RuntimeAnimatorController* c) {
    GameObject* go = make_go(name, nullptr);
    auto* a = new Animator();
    go->add_component(a);
    a->controller = c;
    a->ensure_initialized();
    return a;
}

void test_avatar_data() {
    // A minimal AvatarConstant with nested OffsetPtr.data, a variable-size staticvector and
    // fields following it. The real-player probe additionally covers the full serialized asset.
    serialize::TypeTree tree;
    auto node = [&](int level, const char* type, const char* name, int size = -1) {
        tree.add_node(uint8_t(level), type, name, size, 0, 1, 0);
    };
    node(0, "AvatarConstant", "Base");
    node(1, "OffsetPtr", "m_Human");
    node(2, "Human", "data");
    node(3, "staticvector", "m_HumanBoneIndex");
    node(4, "Array", "Array");
    node(5, "int", "size", 4);
    node(5, "int", "data", 4);
    node(3, "float", "m_Scale", 4);
    node(1, "int", "m_RootMotionBoneIndex", 4);
    expect(tree.finish(), "avatar type tree is well formed");
    auto program = serialize::Program::compile(tree, anim::AvatarData::fields, nullptr);
    const uint32_t data[] = {2, 1, 7, 0x40000000, 3};
    auto* bytes = reinterpret_cast<const uint8_t*>(data);
    serialize::ByteReader reader(bytes, sizeof data);
    anim::AvatarData avatar;
    expect(program && program->run(reader, &avatar, 0) && avatar.body == std::vector<int32_t>({1,7}) &&
           avatar.scale == 2 && avatar.motion_index == 3 && !avatar.is_human(),
           "AvatarConstant reads typed vectors and scalar fields safely with a missing skeleton");
    serialize::ByteReader truncated(bytes, sizeof data - 1);
    expect(program && !program->run(truncated, &avatar, 0), "reject truncated avatar data");
}

void test_recorder_playback_icalls() {
    using VoidInjected = void (*)(intptr_t);
    using StartRecInjected = void (*)(intptr_t, int32_t);
    using GetModeInjected = int32_t (*)(intptr_t);
    using GetFloatInjected = float (*)(intptr_t);
    using SetFloatInjected = void (*)(intptr_t, float);

    auto* start_pb_inj = reinterpret_cast<VoidInjected>(
        icalls::registered_for_test("UnityEngine.Animator::StartPlayback_Injected(System.IntPtr)"));
    auto* stop_pb_inj = reinterpret_cast<VoidInjected>(
        icalls::registered_for_test("UnityEngine.Animator::StopPlayback_Injected(System.IntPtr)"));
    auto* start_rec_inj = reinterpret_cast<StartRecInjected>(
        icalls::registered_for_test("UnityEngine.Animator::StartRecording_Injected(System.IntPtr,System.Int32)"));
    auto* stop_rec_inj = reinterpret_cast<VoidInjected>(
        icalls::registered_for_test("UnityEngine.Animator::StopRecording_Injected(System.IntPtr)"));
    auto* get_mode_inj = reinterpret_cast<GetModeInjected>(
        icalls::registered_for_test("UnityEngine.Animator::get_recorderMode_Injected(System.IntPtr)"));
    auto* get_start_inj = reinterpret_cast<GetFloatInjected>(
        icalls::registered_for_test("UnityEngine.Animator::GetRecorderStartTime_Injected(System.IntPtr)"));
    auto* get_stop_inj = reinterpret_cast<GetFloatInjected>(
        icalls::registered_for_test("UnityEngine.Animator::GetRecorderStopTime_Injected(System.IntPtr)"));
    auto* get_pb_time_inj = reinterpret_cast<GetFloatInjected>(
        icalls::registered_for_test("UnityEngine.Animator::get_playbackTime_Injected(System.IntPtr)"));
    auto* set_pb_time_inj = reinterpret_cast<SetFloatInjected>(
        icalls::registered_for_test("UnityEngine.Animator::set_playbackTime_Injected(System.IntPtr,System.Single)"));

    expect(start_pb_inj != nullptr && stop_pb_inj != nullptr && start_rec_inj != nullptr && stop_rec_inj != nullptr &&
               get_mode_inj != nullptr && get_start_inj != nullptr && get_stop_inj != nullptr &&
               get_pb_time_inj != nullptr && set_pb_time_inj != nullptr,
           "Animator recorder/playback Unity 6 _Injected icalls registered");

    void* start_pb_dir = icalls::registered_for_test("UnityEngine.Animator::StartPlayback()");
    void* stop_pb_dir = icalls::registered_for_test("UnityEngine.Animator::StopPlayback()");
    void* start_rec_dir = icalls::registered_for_test("UnityEngine.Animator::StartRecording(System.Int32)");
    void* stop_rec_dir = icalls::registered_for_test("UnityEngine.Animator::StopRecording()");
    void* get_mode_dir = icalls::registered_for_test("UnityEngine.Animator::get_recorderMode()");
    void* get_start_dir = icalls::registered_for_test("UnityEngine.Animator::GetRecorderStartTime()");
    void* get_stop_dir = icalls::registered_for_test("UnityEngine.Animator::GetRecorderStopTime()");
    void* get_pb_time_dir = icalls::registered_for_test("UnityEngine.Animator::get_playbackTime()");
    void* set_pb_time_dir = icalls::registered_for_test("UnityEngine.Animator::set_playbackTime(System.Single)");

    expect(start_pb_dir != nullptr && stop_pb_dir != nullptr && start_rec_dir != nullptr && stop_rec_dir != nullptr &&
               get_mode_dir != nullptr && get_start_dir != nullptr && get_stop_dir != nullptr &&
               get_pb_time_dir != nullptr && set_pb_time_dir != nullptr,
           "Animator recorder/playback Unity 2020 direct icalls registered");

    // Null receiver safety.
    start_pb_inj(0);
    stop_pb_inj(0);
    start_rec_inj(0, 0);
    stop_rec_inj(0);
    expect(get_mode_inj(0) == static_cast<int32_t>(anim::RecorderMode::Offline) &&
               near(get_start_inj(0), -1.0f) && near(get_stop_inj(0), -1.0f) && near(get_pb_time_inj(0), -1.0f),
           "Animator recorder/playback icalls handle null receiver safely");

    GameObject* go = make_go("recorder-playback", nullptr);
    auto* an = new Animator();
    go->add_component(an);
    const auto ptr = reinterpret_cast<intptr_t>(an);

    constexpr int32_t kOffline = static_cast<int32_t>(anim::RecorderMode::Offline);
    constexpr int32_t kPlayback = static_cast<int32_t>(anim::RecorderMode::Playback);
    constexpr int32_t kRecord = static_cast<int32_t>(anim::RecorderMode::Record);

    // Initial state: Offline, start/stop/playback times -1.
    expect(get_mode_inj(ptr) == kOffline && near(get_start_inj(ptr), -1.0f) && near(get_stop_inj(ptr), -1.0f) &&
               near(get_pb_time_inj(ptr), -1.0f),
           "Animator recorder starts Offline with -1 times");

    // Invalid transitions while Offline are safe no-ops.
    stop_rec_inj(ptr);
    stop_pb_inj(ptr);
    start_rec_inj(ptr, -1);
    expect(get_mode_inj(ptr) == kOffline, "Animator recorder ignores StopRecording, StopPlayback, and negative StartRecording while Offline");

    // Offline -> Record (frameCount=0 unlimited) -> Offline; invalid transitions while Recording are no-ops.
    set_pb_time_inj(ptr, 1.25f);
    start_rec_inj(ptr, 0);
    expect(get_mode_inj(ptr) == kRecord && near(get_pb_time_inj(ptr), -1.0f) &&
               near(get_start_inj(ptr), -1.0f) && near(get_stop_inj(ptr), -1.0f),
           "StartRecording(0) transitions Offline -> Record and clears playbackTime");

    start_pb_inj(ptr);
    stop_pb_inj(ptr);
    start_rec_inj(ptr, 60);
    expect(get_mode_inj(ptr) == kRecord, "StartPlayback/StopPlayback/StartRecording while Recording are safe no-ops");

    stop_rec_inj(ptr);
    expect(get_mode_inj(ptr) == kOffline && near(get_start_inj(ptr), -1.0f) && near(get_stop_inj(ptr), -1.0f),
           "StopRecording transitions Record -> Offline");

    // Offline -> Record (positive frameCount) -> Offline.
    start_rec_inj(ptr, 120);
    expect(get_mode_inj(ptr) == kRecord, "StartRecording(positive) transitions Offline -> Record");
    stop_rec_inj(ptr);
    expect(get_mode_inj(ptr) == kOffline, "StopRecording transitions back to Offline");

    // Offline -> Playback -> Offline; playbackTime preserved during Playback and reset to -1 on StopPlayback.
    start_pb_inj(ptr);
    expect(get_mode_inj(ptr) == kPlayback, "StartPlayback transitions Offline -> Playback");
    set_pb_time_inj(ptr, 2.5f);
    expect(near(get_pb_time_inj(ptr), 2.5f), "playbackTime updates while in Playback mode");

    start_rec_inj(ptr, 30);
    stop_rec_inj(ptr);
    start_pb_inj(ptr);
    expect(get_mode_inj(ptr) == kPlayback && near(get_pb_time_inj(ptr), 2.5f),
           "StartRecording/StopRecording/StartPlayback while in Playback are safe no-ops");

    stop_pb_inj(ptr);
    expect(get_mode_inj(ptr) == kOffline && near(get_pb_time_inj(ptr), -1.0f),
           "StopPlayback transitions Playback -> Offline and resets playbackTime to -1");

    // Repeated StopPlayback while Offline is a safe no-op.
    stop_pb_inj(ptr);
    expect(get_mode_inj(ptr) == kOffline && near(get_pb_time_inj(ptr), -1.0f),
           "StopPlayback while already Offline stays Offline");

    player::destroy_immediate(go);
    flush_graveyard();
}

void test_audiosource_light_and_playback_time() {
    auto finalize_ctrl = [](RuntimeAnimatorController* c) {
        std::const_pointer_cast<anim::ControllerData>(c->data)->finalize();
    };

    // 1. AudioSource (ClassID 82) animated properties (before audio engine starts: must not lazily start mixer).
    {
        expect(h("m_Volume") == 0xf4a59a16u, "AudioSource.m_Volume CRC32 matches 0xf4a59a16");
        GameObject* go = make_go("audio-anim", nullptr);
        auto* src = new audio::AudioSourceComponent();
        src->source.volume = 0.8f;
        src->source.pitch = 1.0f;
        src->source.priority = 128;
        src->source.pan = 0.0f;
        src->source.loop = false;
        src->source.mute = false;
        src->spatial.doppler_level = 1.0f;
        src->spatial.min_distance = 1.0f;
        src->spatial.max_distance = 500.0f;
        src->spatial.blend = 0.2f;
        src->spatial.spread = 0.0f;
        src->spatial.zone_mix = 1.0f;
        go->add_component(src);

        auto drive_data = std::make_shared<anim::ClipData>();
        auto add_as = [&](const char* prop, float v0, float v1) {
            const uint32_t idx = drive_data->streamed_count;
            add_streamed_curve(*drive_data, {{0.0f, v0}, {1.0f, v1}}, true);
            anim::Binding b{};
            b.attribute = h(prop);
            b.type_id = int(ClassID::AudioSource);
            b.curves = 1;
            b.first_curve = idx;
            drive_data->bindings.push_back(b);
        };
        add_as("m_Volume", 0.8f, 0.2f);
        add_as("m_Pitch", 1.0f, 2.0f);
        add_as("Priority", 64.0f, 200.0f);
        add_as("Pan2D", -0.5f, 0.5f);
        add_as("DopplerLevel", 0.5f, 2.5f);
        add_as("MinDistance", 2.0f, 10.0f);
        add_as("MaxDistance", 100.0f, 200.0f);
        add_as("Loop", 1.0f, 1.0f);
        add_as("Mute", 1.0f, 1.0f);
        add_as("panLevelCustomCurve.m_Curve.Array.data[0].value", 0.0f, 1.0f);
        add_as("spreadCustomCurve.m_Curve.Array.data[0].value", 0.0f, 0.5f);
        add_as("reverbZoneMixCustomCurve.m_Curve.Array.data[0].value", 1.0f, 0.4f);

        auto* drive_clip = make_clip("AudioDrive", 1.0f, false, drive_data);
        auto* rest_clip = make_clip("AudioRest", 1.0f, false, std::make_shared<anim::ClipData>());

        auto clamp_data = std::make_shared<anim::ClipData>();
        add_streamed_curve(*clamp_data, {{0.0f, 2.5f}, {1.0f, -0.5f}}, true);
        {
            anim::Binding b{};
            b.attribute = h("m_Volume");
            b.type_id = int(ClassID::AudioSource);
            b.first_curve = 0;
            clamp_data->bindings.push_back(b);
        }
        add_streamed_curve(*clamp_data, {{0.0f, 5.0f}, {1.0f, -5.0f}}, true);
        {
            anim::Binding b{};
            b.attribute = h("m_Pitch");
            b.type_id = int(ClassID::AudioSource);
            b.first_curve = 1;
            clamp_data->bindings.push_back(b);
        }
        auto* clamp_clip = make_clip("AudioClamp", 1.0f, false, clamp_data);

        anim::StateMachine sm;
        sm.states.push_back(state("Drive", 0));
        sm.states.push_back(state("Rest", 1));
        sm.states.push_back(state("Clamp", 2));
        sm.default_state = 0;

        auto* c = make_ctrl({drive_clip, rest_clip, clamp_clip}, {}, {sm}, {anim::Layer{}});
        finalize_ctrl(c);
        auto* an = new Animator();
        go->add_component(an);
        an->controller = c;
        an->ensure_initialized();

        const bool audio_was_started = audio::started();
        anim::update(0.5f, 0.5f, 1.0f);
        expect(!audio_was_started ? !audio::started() : true,
               "AudioSource animated write does not lazily start audio mixer");
        expect(near(src->source.volume, 0.5f), "AudioSource.m_Volume midpoint = 0.5");
        expect(near(src->source.pitch, 1.5f), "AudioSource.m_Pitch midpoint = 1.5");
        expect(src->source.priority == 132, "AudioSource.Priority midpoint = 132");
        expect(near(src->source.pan, 0.0f), "AudioSource.Pan2D midpoint = 0.0");
        expect(near(src->spatial.doppler_level, 1.5f), "AudioSource.DopplerLevel midpoint = 1.5");
        expect(near(src->spatial.min_distance, 6.0f), "AudioSource.MinDistance midpoint = 6.0");
        expect(near(src->spatial.max_distance, 150.0f), "AudioSource.MaxDistance midpoint = 150.0");
        expect(src->source.loop, "AudioSource.Loop animated true");
        expect(src->source.mute, "AudioSource.Mute animated true");
        expect(near(src->spatial.blend, 0.5f), "AudioSource spatialBlend curve midpoint = 0.5");
        expect(near(src->spatial.spread, 90.0f), "AudioSource spread curve midpoint = 90 deg");
        expect(near(src->spatial.zone_mix, 0.7f), "AudioSource reverbZoneMix curve midpoint = 0.7");

        anim::update(0.5f, 0.5f, 1.0f);
        expect(near(src->source.volume, 0.2f), "AudioSource.m_Volume end = 0.2");
        expect(near(src->source.pitch, 2.0f), "AudioSource.m_Pitch end = 2.0");
        expect(src->source.priority == 200, "AudioSource.Priority end = 200");
        expect(near(src->source.pan, 0.5f), "AudioSource.Pan2D end = 0.5");
        expect(near(src->spatial.spread, 180.0f), "AudioSource spread curve end = 180 deg");
        expect(near(src->spatial.zone_mix, 0.4f), "AudioSource reverbZoneMix curve end = 0.4");

        // Clamping bounds on volume [0, 1] and pitch [-3, 3].
        anim::play(an, h("Clamp"), 0, 0.0f, false);
        anim::update(0.0f, 0.0f, 1.0f);
        expect(near(src->source.volume, 1.0f) && near(src->source.pitch, 3.0f),
               "AudioSource animated volume/pitch clamp upper bounds");
        anim::update(1.0f, 1.0f, 1.0f);
        expect(near(src->source.volume, 0.0f) && near(src->source.pitch, -3.0f),
               "AudioSource animated volume/pitch clamp lower bounds");

        // Transition to an empty WriteDefaults state restores all bind-time defaults.
        anim::play(an, h("Rest"), 0, 0.0f, false);
        anim::update(0.1f, 0.1f, 1.0f);
        expect(near(src->source.volume, 0.8f) && near(src->source.pitch, 1.0f) &&
                   src->source.priority == 128 && near(src->source.pan, 0.0f) &&
                   !src->source.loop && !src->source.mute &&
                   near(src->spatial.doppler_level, 1.0f) && near(src->spatial.min_distance, 1.0f) &&
                   near(src->spatial.max_distance, 500.0f) && near(src->spatial.blend, 0.2f) &&
                   near(src->spatial.spread, 0.0f) && near(src->spatial.zone_mix, 1.0f),
               "AudioSource WriteDefaults restores all bind-time defaults");

        player::destroy_immediate(go);
        retire_object(c);
        retire_object(drive_clip);
        retire_object(rest_clip);
        retire_object(clamp_clip);
        flush_graveyard();
    }

    // 2. Light (ClassID 108) animated properties (both custom_type=0 and custom_type=kCustomLight).
    {
        GameObject* go = make_go("light-anim", nullptr);
        auto* l = new render::Light();
        l->type = render::Light::Point;
        l->color = {1.0f, 0.8f, 0.6f, 1.0f};
        l->intensity = 1.0f;
        l->range = 10.0f;
        l->spot_angle = 30.0f;
        l->inner_spot_angle = 20.0f;
        l->cookie_size = 10.0f;
        l->bounce_intensity = 1.0f;
        l->color_temperature = 6500.0f;
        l->use_color_temperature = false;
        l->shadow_strength = 1.0f;
        l->shadow_bias = 0.05f;
        l->shadow_normal_bias = 0.4f;
        l->shadow_near_plane = 0.2f;
        go->add_component(l);

        auto drive_data = std::make_shared<anim::ClipData>();
        auto add_lt = [&](const char* prop, float v0, float v1, uint8_t custom) {
            const uint32_t idx = drive_data->streamed_count;
            add_streamed_curve(*drive_data, {{0.0f, v0}, {1.0f, v1}}, true);
            anim::Binding b{};
            b.attribute = h(prop);
            b.type_id = int(ClassID::Light);
            b.custom_type = custom;
            b.curves = 1;
            b.first_curve = idx;
            drive_data->bindings.push_back(b);
        };
        add_lt("m_Intensity", 2.0f, -1.0f, anim::kCustomLight);
        add_lt("m_Range", 10.0f, 30.0f, 0);
        add_lt("m_SpotAngle", 30.0f, 60.0f, anim::kCustomLight);
        add_lt("m_InnerSpotAngle", 20.0f, 40.0f, 0);
        add_lt("m_Color.r", 1.0f, 0.2f, anim::kCustomLight);
        add_lt("m_Color.g", 0.8f, 0.4f, anim::kCustomLight);
        add_lt("m_Color.b", 0.6f, 0.0f, 0);
        add_lt("m_Color.a", 1.0f, 0.5f, 0);
        add_lt("m_BounceIntensity", 1.0f, 2.0f, 0);
        add_lt("m_ColorTemperature", 6500.0f, 3500.0f, 0);
        add_lt("m_UseColorTemperature", 1.0f, 1.0f, 0);
        add_lt("m_Shadows.m_Strength", 1.0f, 0.2f, 0);
        add_lt("m_Shadows.m_Bias", 0.05f, 0.15f, 0);
        add_lt("m_Shadows.m_NormalBias", 0.4f, 0.8f, 0);
        add_lt("m_Shadows.m_NearPlane", 0.2f, 0.6f, 0);
        add_lt("m_CookieSize", 10.0f, 20.0f, 0);

        auto* drive_clip = make_clip("LightDrive", 1.0f, false, drive_data);
        auto* rest_clip = make_clip("LightRest", 1.0f, false, std::make_shared<anim::ClipData>());

        anim::StateMachine sm;
        sm.states.push_back(state("Drive", 0));
        sm.states.push_back(state("Rest", 1));
        sm.default_state = 0;

        auto* c = make_ctrl({drive_clip, rest_clip}, {}, {sm}, {anim::Layer{}});
        finalize_ctrl(c);
        auto* an = new Animator();
        go->add_component(an);
        an->controller = c;
        an->ensure_initialized();

        auto sample_point_block = [&]() -> const render::LightBlock* {
            auto box_bounds = [](const void*, Vector3& center, Vector3& extents) {
                center = {0, 0, 0};
                extents = {0.5f, 0.5f, 0.5f};
            };
            render::LightTarget lt{nullptr, 0, box_bounds, nullptr};
            render::ScopedLightTarget slt(&lt);
            render::begin_camera_lighting();
            const render::ObjectLights& ol = render::object_lights(render::OnePassLightMode::Off);
            return ol.add_count == 1 ? ol.add[0] : nullptr;
        };

        const render::LightBlock* lb0 = sample_point_block();
        const uint64_t ver0 = lb0 ? lb0->version : 0;
        expect(lb0 != nullptr && near(lb0->light_color[0], 1.0f) && near(lb0->inverse_range, 0.1f),
               "Light initial ForwardAdd block reflects bind-time defaults");

        anim::update(0.5f, 0.5f, 1.0f);
        const render::LightBlock* lb1 = sample_point_block();
        expect(lb1 != nullptr && lb1->version > ver0 && near(lb1->light_color[0], 0.3f) &&
                   near(lb1->inverse_range, 1.0f / 20.0f),
               "Light animated update refreshes ForwardAdd light block");
        expect(near(l->intensity, 0.5f), "Light.m_Intensity midpoint = 0.5 (customType=25)");
        expect(near(l->range, 20.0f), "Light.m_Range midpoint = 20.0");
        expect(near(l->spot_angle, 45.0f), "Light.m_SpotAngle midpoint = 45.0");
        expect(near(l->inner_spot_angle, 30.0f), "Light.m_InnerSpotAngle midpoint = 30.0");
        expect(near(l->color.r, 0.6f) && near(l->color.g, 0.6f) &&
                   near(l->color.b, 0.3f) && near(l->color.a, 0.75f),
               "Light.m_Color.rgba midpoint matches");
        expect(near(l->bounce_intensity, 1.5f), "Light.m_BounceIntensity midpoint = 1.5");
        expect(near(l->color_temperature, 5000.0f) && l->use_color_temperature,
               "Light color temperature midpoint and toggle match");
        expect(near(l->shadow_strength, 0.6f) && near(l->shadow_bias, 0.1f) &&
                   near(l->shadow_normal_bias, 0.6f) && near(l->shadow_near_plane, 0.4f),
               "Light shadow properties midpoint match");
        expect(near(l->cookie_size, 15.0f), "Light.m_CookieSize midpoint = 15.0");

        // End of clip: negative m_Intensity clamps to 0 and removes the light from ForwardAdd.
        anim::update(0.5f, 0.5f, 1.0f);
        expect(near(l->intensity, 0.0f), "Light.m_Intensity clamps negative values to 0");
        expect(near(l->range, 30.0f) && near(l->color.r, 0.2f), "Light end values match");
        expect(sample_point_block() == nullptr, "Light clamped to intensity=0 drops out of ForwardAdd");

        // Steady-state frame at end of non-looping clip must not dirty lighting generation.
        const uint64_t epoch_end = render::lighting_global_epoch_for_test();
        anim::update(0.5f, 0.5f, 1.0f);
        (void)sample_point_block();
        expect(render::lighting_global_epoch_for_test() == epoch_end,
               "Light unchanged steady-state animated frame does not bump lighting generation");

        // Transition to empty WriteDefaults state restores all bind-time defaults.
        anim::play(an, h("Rest"), 0, 0.0f, false);
        anim::update(0.1f, 0.1f, 1.0f);
        const render::LightBlock* lb_rest = sample_point_block();
        expect(lb_rest != nullptr && render::lighting_global_epoch_for_test() > epoch_end &&
                   near(lb_rest->light_color[0], 1.0f) && near(lb_rest->inverse_range, 0.1f),
               "Light WriteDefaults restoration refreshes ForwardAdd light block");
        expect(near(l->intensity, 1.0f) && near(l->range, 10.0f) && near(l->spot_angle, 30.0f) &&
                   near(l->inner_spot_angle, 20.0f) && near(l->color.r, 1.0f) && near(l->color.g, 0.8f) &&
                   near(l->color.b, 0.6f) && near(l->color.a, 1.0f) && near(l->bounce_intensity, 1.0f) &&
                   near(l->color_temperature, 6500.0f) && !l->use_color_temperature &&
                   near(l->shadow_strength, 1.0f) && near(l->shadow_bias, 0.05f) &&
                   near(l->shadow_normal_bias, 0.4f) && near(l->shadow_near_plane, 0.2f) &&
                   near(l->cookie_size, 10.0f),
               "Light WriteDefaults restores all bind-time defaults");

        player::destroy_immediate(go);
        retire_object(c);
        retire_object(drive_clip);
        retire_object(rest_clip);
        flush_graveyard();
    }

    // 2b. Cross-clip Light customType=25 (kCustomLight) vs customType=0 slot sharing under WriteDefaults,
    //     same-clip duplicate-slot detection, and Unity 6.3 m_CookieSize2D.x alias.
    {
        GameObject* go = make_go("light-cross-custom", nullptr);
        auto* l = new render::Light();
        l->type = render::Light::Point;
        l->intensity = 1.0f;
        l->cookie_size = 10.0f;
        go->add_component(l);

        auto make_const_light_clip = [&](const char* name,
                                         std::initializer_list<std::tuple<const char*, float, uint8_t>> entries) {
            auto d = std::make_shared<anim::ClipData>();
            uint32_t idx = 0;
            for (const auto& [prop, val, custom] : entries) {
                d->constants.push_back(val);
                anim::Binding b{};
                b.attribute = h(prop);
                b.type_id = int(ClassID::Light);
                b.custom_type = custom;
                b.curves = 1;
                b.first_curve = idx++;
                d->bindings.push_back(b);
            }
            return make_clip(name, 1.0f, false, d);
        };

        auto* clip_a = make_const_light_clip(
            "LightCustom25", {{"m_Intensity", 3.0f, anim::kCustomLight}, {"m_CookieSize2D.x", 24.0f, 0}});
        auto* clip_b = make_const_light_clip("LightCustom0", {{"m_Intensity", 5.0f, 0}});
        auto* clip_rest = make_clip("LightCrossRest", 1.0f, false, std::make_shared<anim::ClipData>());
        auto* clip_dup = make_const_light_clip(
            "LightDupSameClip", {{"m_Intensity", 2.0f, anim::kCustomLight}, {"m_Intensity", 4.0f, 0}});
        clip_dup->data->ensure_meta();
        expect(clip_dup->data->has_duplicate_slot_keys,
               "ClipData::ensure_meta marks same-clip Light customType=25 and customType=0 as duplicate slot keys");

        anim::StateMachine sm;
        sm.states.push_back(state("A", 0));
        sm.states.push_back(state("B", 1));
        sm.states.push_back(state("Rest", 2));
        sm.default_state = 0;

        auto* c = make_ctrl({clip_a, clip_b, clip_rest}, {}, {sm}, {anim::Layer{}});
        finalize_ctrl(c);
        auto* an = new Animator();
        go->add_component(an);
        an->controller = c;
        an->ensure_initialized();

        // State A (customType=25): must not be clobbered to bind default (1.0) by State B's customType=0 binding.
        anim::update(0.1f, 0.1f, 1.0f);
        expect(an->runtime && an->runtime->slots.size() == 2,
               "Light customType=25 and customType=0 bindings collapse into one shared slot (2 total with m_CookieSize2D.x)");
        expect(near(l->intensity, 3.0f) && near(l->cookie_size, 24.0f),
               "Light customType=25 clip drives m_Intensity without WriteDefaults clobber from customType=0 clip and drives m_CookieSize2D.x");

        // State B (customType=0): must drive m_Intensity to 5.0 without clobber from State A's customType=25 binding,
        // while WriteDefaults restores m_CookieSize2D.x to bind default (10.0).
        anim::play(an, h("B"), 0, 0.0f, false);
        anim::update(0.1f, 0.1f, 1.0f);
        expect(near(l->intensity, 5.0f) && near(l->cookie_size, 10.0f),
               "Light customType=0 clip shares slot with customType=25 under WriteDefaults and restores unkeyed cookie size");

        // Switch back to State A and then to empty Rest state to verify WriteDefaults restores bind default (1.0).
        anim::play(an, h("A"), 0, 0.0f, false);
        anim::update(0.1f, 0.1f, 1.0f);
        expect(near(l->intensity, 3.0f), "Light switches back to customType=25 state cleanly");

        anim::play(an, h("Rest"), 0, 0.0f, false);
        anim::update(0.1f, 0.1f, 1.0f);
        expect(near(l->intensity, 1.0f) && near(l->cookie_size, 10.0f),
               "Light empty WriteDefaults state restores shared m_Intensity slot to bind-time default");

        player::destroy_immediate(go);
        retire_object(c);
        retire_object(clip_a);
        retire_object(clip_b);
        retire_object(clip_rest);
        retire_object(clip_dup);
        flush_graveyard();
    }

    // 2b2. Square Light cookie (cookie_size=10, cookie_size_y=0 sentinel) blending m_CookieSize2D.y
    //      halfway toward 20 must capture bind-time default 10 (not 0) and evaluate to 15.
    {
        GameObject* go = make_go("light-cookie-size-y-blend", nullptr);
        auto* l = new render::Light();
        l->type = render::Light::Directional;
        l->cookie_size = 10.0f;
        l->cookie_size_y = 0.0f;  // square sentinel
        go->add_component(l);

        auto y20_data = std::make_shared<anim::ClipData>();
        y20_data->constants.push_back(20.0f);
        anim::Binding by{};
        by.attribute = h("m_CookieSize2D.y");
        by.type_id = int(ClassID::Light);
        by.curves = 1;
        by.first_curve = 0;
        y20_data->bindings.push_back(by);

        auto* clip_rest = make_clip("CookieYRest", 1.0f, true, std::make_shared<anim::ClipData>());
        auto* clip_y20 = make_clip("CookieY20", 1.0f, true, y20_data);

        anim::StateMachine sm;
        sm.states.push_back(state("Rest", 0));
        sm.states.push_back(state("Y20", 1));
        sm.default_state = 0;

        auto* c = make_ctrl({clip_rest, clip_y20}, {}, {sm}, {anim::Layer{}});
        finalize_ctrl(c);
        auto* an = new Animator();
        go->add_component(an);
        an->controller = c;
        an->ensure_initialized();

        anim::update(0.1f, 0.1f, 1.0f);
        expect(near(l->effective_cookie_size_y(), 10.0f),
               "Light m_CookieSize2D.y starts at square effective default 10.0");

        anim::cross_fade(an, h("Y20"), 1.0f, 0, 0, 0, true);
        anim::update(0.5f, 0.5f, 1.0f);
        expect(near(l->cookie_size_y, 15.0f) && near(l->effective_cookie_size_y(), 15.0f),
               "Light square cookie blended halfway to m_CookieSize2D.y=20 evaluates to 15.0 (not 10.0)");

        anim::play(an, h("Rest"), 0, 0.0f, false);
        anim::update(0.1f, 0.1f, 1.0f);
        expect(near(l->effective_cookie_size_y(), 10.0f),
               "Light WriteDefaults restores m_CookieSize2D.y bind-time default 10.0");

        player::destroy_immediate(go);
        retire_object(c);
        retire_object(clip_rest);
        retire_object(clip_y20);
        flush_graveyard();
    }

    // 2c. Light setter guards: NaN/+Inf/-Inf rejection on float/intensity/enum setters and enum range clamping.
    {
        GameObject* go = make_go("light-guards", nullptr);
        auto* l = new render::Light();
        l->type = render::Light::Point;  // 2
        l->color = {0.4f, 0.5f, 0.6f, 0.8f};
        l->intensity = 2.0f;
        l->range = 15.0f;
        l->shadows = 1;
        l->render_mode = render::Light::ForcePixel;  // 1
        go->add_component(l);

        auto make_guard_clip = [&](const char* name, float intensity, float range, float color_r, float shadows,
                                   float type_v, float render_mode) {
            auto d = std::make_shared<anim::ClipData>();
            const std::pair<const char*, float> items[] = {
                {"m_Intensity", intensity}, {"m_Range", range}, {"m_Color.r", color_r},
                {"m_Shadows.m_Type", shadows}, {"m_Type", type_v}, {"m_RenderMode", render_mode},
            };
            uint32_t idx = 0;
            for (const auto& [prop, val] : items) {
                d->constants.push_back(val);
                anim::Binding b{};
                b.attribute = h(prop);
                b.type_id = int(ClassID::Light);
                b.curves = 1;
                b.first_curve = idx++;
                d->bindings.push_back(b);
            }
            return make_clip(name, 1.0f, false, d);
        };

        const float qnan = std::numeric_limits<float>::quiet_NaN();
        const float pinf = std::numeric_limits<float>::infinity();
        const float ninf = -std::numeric_limits<float>::infinity();
        auto* clip_nan = make_guard_clip("LightNaN", qnan, qnan, qnan, qnan, qnan, qnan);
        auto* clip_pinf = make_guard_clip("LightPosInf", pinf, pinf, pinf, pinf, pinf, pinf);
        auto* clip_ninf = make_guard_clip("LightNegInf", ninf, ninf, ninf, ninf, ninf, ninf);
        auto* clip_hi = make_guard_clip("LightEnumHigh", 2.5f, 20.0f, 0.7f, 1e20f, 1e20f, 1e20f);
        auto* clip_lo = make_guard_clip("LightEnumLow", 2.5f, 20.0f, 0.7f, -1e20f, -1e20f, -1e20f);
        auto* clip_mid = make_guard_clip("LightEnumMid", 2.5f, 20.0f, 0.7f, 1.0f, 3.0f, 1.0f);

        anim::StateMachine sm;
        sm.states.push_back(state("NaN", 0));
        sm.states.push_back(state("PosInf", 1));
        sm.states.push_back(state("NegInf", 2));
        sm.states.push_back(state("EnumHigh", 3));
        sm.states.push_back(state("EnumLow", 4));
        sm.states.push_back(state("EnumMid", 5));
        sm.default_state = 0;

        auto* c = make_ctrl({clip_nan, clip_pinf, clip_ninf, clip_hi, clip_lo, clip_mid}, {}, {sm}, {anim::Layer{}});
        finalize_ctrl(c);
        auto* an = new Animator();
        go->add_component(an);
        an->controller = c;
        an->ensure_initialized();

        auto expect_unchanged = [&](const char* label) {
            expect(near(l->intensity, 2.0f) && near(l->range, 15.0f) && near(l->color.r, 0.4f) && l->shadows == 1 &&
                       l->type == render::Light::Point && l->render_mode == render::Light::ForcePixel,
                   label);
        };

        anim::update(0.1f, 0.1f, 1.0f);
        expect_unchanged("Light setters ignore NaN across intensity, floats, and enums");

        anim::play(an, h("PosInf"), 0, 0.0f, false);
        anim::update(0.1f, 0.1f, 1.0f);
        expect_unchanged("Light setters ignore +Inf across intensity, floats, and enums");

        anim::play(an, h("NegInf"), 0, 0.0f, false);
        anim::update(0.1f, 0.1f, 1.0f);
        expect_unchanged("Light setters ignore -Inf across intensity, floats, and enums");

        anim::play(an, h("EnumHigh"), 0, 0.0f, false);
        anim::update(0.1f, 0.1f, 1.0f);
        expect(l->shadows == 2 && l->type == render::Light::Disc && l->render_mode == render::Light::ForceVertex,
               "Light enum setters clamp large positive out-of-range floats to upper bounds");

        anim::play(an, h("EnumLow"), 0, 0.0f, false);
        anim::update(0.1f, 0.1f, 1.0f);
        expect(l->shadows == 0 && l->type == render::Light::Spot && l->render_mode == render::Light::Auto,
               "Light enum setters clamp large negative out-of-range floats to 0");

        anim::play(an, h("EnumMid"), 0, 0.0f, false);
        anim::update(0.1f, 0.1f, 1.0f);
        expect(l->shadows == 1 && l->type == render::Light::Rectangle && l->render_mode == render::Light::ForcePixel,
               "Light enum setters apply valid in-range values");

        player::destroy_immediate(go);
        retire_object(c);
        retire_object(clip_nan);
        retire_object(clip_pinf);
        retire_object(clip_ninf);
        retire_object(clip_hi);
        retire_object(clip_lo);
        retire_object(clip_mid);
        flush_graveyard();
    }

    // 3. Animator.playbackTime getter/setter and icall registrations (injected & direct).
    {
        using GetPlaybackInjected = float (*)(intptr_t);
        using SetPlaybackInjected = void (*)(intptr_t, float);
        auto* get_inj = reinterpret_cast<GetPlaybackInjected>(
            icalls::registered_for_test("UnityEngine.Animator::get_playbackTime_Injected(System.IntPtr)"));
        auto* set_inj = reinterpret_cast<SetPlaybackInjected>(
            icalls::registered_for_test("UnityEngine.Animator::set_playbackTime_Injected(System.IntPtr,System.Single)"));
        void* get_dir = icalls::registered_for_test("UnityEngine.Animator::get_playbackTime()");
        void* set_dir = icalls::registered_for_test("UnityEngine.Animator::set_playbackTime(System.Single)");
        expect(get_inj != nullptr && set_inj != nullptr && get_dir != nullptr && set_dir != nullptr,
               "Animator playbackTime icalls registered (injected and direct)");

        GameObject* go = make_go("playback-time", nullptr);
        auto* an = new Animator();
        go->add_component(an);
        const auto ptr = reinterpret_cast<intptr_t>(an);
        expect(near(anim::playback_time(nullptr), -1.0f) && near(get_inj(ptr), -1.0f),
               "Animator.playbackTime defaults to -1 without active recorder");

        set_inj(ptr, 0.0f);
        expect(near(get_inj(ptr), 0.0f), "Animator.playbackTime accepts 0");
        set_inj(ptr, 2.75f);
        expect(near(get_inj(ptr), 2.75f), "Animator.playbackTime stores positive value");
        set_inj(ptr, -4.0f);
        expect(near(get_inj(ptr), 0.0f), "Animator.playbackTime clamps negative value to 0");
        set_inj(ptr, 1.5f);
        set_inj(ptr, std::numeric_limits<float>::quiet_NaN());
        set_inj(ptr, std::numeric_limits<float>::infinity());
        set_inj(ptr, -std::numeric_limits<float>::infinity());
        expect(near(get_inj(ptr), 1.5f), "Animator.playbackTime ignores NaN and infinities");

        player::destroy_immediate(go);
        flush_graveyard();
    }

    // 4. AudioSource animated m_Volume / m_Pitch live voice propagation in the mixer.
    {
        radical::test::set_env("RADICAL_AUDIO", "null");
        radical::test::set_env("RADICAL_AUDIO_CLOCK", "frames");
        radical::test::set_env("RADICAL_AUDIO_RATE", "48000");
        audio::Mixer* m = audio::mixer();
        expect(m != nullptr, "AudioSource live animation test opens null frame-driven mixer");
        if (m) {
            GameObject* go = make_go("audio-live-anim", nullptr);
            auto* src = new audio::AudioSourceComponent();
            src->source.volume = 1.0f;
            src->source.pitch = 1.0f;
            go->add_component(src);

            auto clip_audio = audio::ClipAudio::from_pcm16("tone", std::vector<int16_t>(48000, 16384), 1, 48000);
            m->set_clip(src->source, clip_audio);
            m->set_loop(src->source, true);
            audio::route_source(src);
            m->play(src->source);

            const int block = m->config().block;
            std::vector<float> pcm(size_t(block) * 2, 0.0f);
            auto measure_peak = [&]() {
                m->render(pcm.data(), block);
                m->render(pcm.data(), block);
                float peak = 0.0f;
                for (float s : pcm) peak = std::max(peak, std::fabs(s));
                return peak;
            };
            const float peak_full = measure_peak();
            expect(peak_full > 0.3f, "AudioSource live voice produces non-zero PCM at volume=1");

            auto fade_data = std::make_shared<anim::ClipData>();
            add_streamed_curve(*fade_data, {{0.0f, 1.0f}, {1.0f, 0.25f}}, true);
            {
                anim::Binding b{};
                b.attribute = h("m_Volume");
                b.type_id = int(ClassID::AudioSource);
                b.first_curve = 0;
                fade_data->bindings.push_back(b);
            }
            add_streamed_curve(*fade_data, {{0.0f, 1.0f}, {1.0f, 1.5f}}, true);
            {
                anim::Binding b{};
                b.attribute = h("m_Pitch");
                b.type_id = int(ClassID::AudioSource);
                b.first_curve = 1;
                fade_data->bindings.push_back(b);
            }
            auto* fade_clip = make_clip("AudioFade", 1.0f, false, fade_data);
            auto* rest_clip = make_clip("AudioFadeRest", 1.0f, false, std::make_shared<anim::ClipData>());

            anim::StateMachine sm;
            sm.states.push_back(state("Fade", 0));
            sm.states.push_back(state("Rest", 1));
            sm.default_state = 0;
            auto* c = make_ctrl({fade_clip, rest_clip}, {}, {sm}, {anim::Layer{}});
            finalize_ctrl(c);
            auto* an = new Animator();
            go->add_component(an);
            an->controller = c;
            an->ensure_initialized();

            const uint32_t pitch_gen_before = src->source.shared->catch_up_gen.load(std::memory_order_acquire);
            anim::update(1.0f, 1.0f, 1.0f);
            const float peak_faded = measure_peak();
            const uint32_t pitch_gen_after = src->source.shared->catch_up_gen.load(std::memory_order_acquire);
            expect(near(peak_faded, peak_full * 0.25f, 0.03f),
                   "AudioSource animated m_Volume scales live playing voice output to 25%");
            expect(pitch_gen_after > pitch_gen_before && near(src->source.pitch, 1.5f),
                   "AudioSource animated m_Pitch updates active voice parameters");

            anim::play(an, h("Rest"), 0, 0.0f, false);
            anim::update(0.1f, 0.1f, 1.0f);
            const float peak_restored = measure_peak();
            expect(near(peak_restored, peak_full, 0.03f) && near(src->source.pitch, 1.0f),
                   "AudioSource WriteDefaults restores live voice volume and pitch");

            audio::stop_source(src);
            player::destroy_immediate(go);
            retire_object(c);
            retire_object(fade_clip);
            retire_object(rest_clip);
            flush_graveyard();
            audio::shutdown();
        }
    }
}

// Simulate the four signatures on distinct classes so we exercise the actual method cache.
void test_ik_signatures() {
    struct Signature { int type; bool byref; };
    static Signature signatures[] = {{IL2CPP_TYPE_STRING, false}, {IL2CPP_TYPE_I4, true},
                                     {IL2CPP_TYPE_I4, false}, {IL2CPP_TYPE_VOID, false}};
    il2cpp::il2cpp_class_get_parent = [](Il2CppClass*) -> Il2CppClass* { return nullptr; };
    il2cpp::il2cpp_class_get_methods = [](Il2CppClass* k, void** iter) -> const MethodInfo* {
        if (*iter) return nullptr;
        *iter = k;
        return reinterpret_cast<const MethodInfo*>(k);
    };
    il2cpp::il2cpp_method_is_instance = [](const MethodInfo*) { return true; };
    il2cpp::il2cpp_method_get_name = [](const MethodInfo*) { return "OnAnimatorIK"; };
    il2cpp::il2cpp_method_get_param_count = [](const MethodInfo* m) -> uint32_t {
        return reinterpret_cast<const Signature*>(m)->type != IL2CPP_TYPE_VOID;
    };
    il2cpp::il2cpp_method_get_return_type = [](const MethodInfo*) {
        return reinterpret_cast<const Il2CppType*>(&signatures[3]);
    };
    il2cpp::il2cpp_method_get_param = [](const MethodInfo* m, uint32_t) {
        return reinterpret_cast<const Il2CppType*>(m);
    };
    il2cpp::il2cpp_type_get_type = [](const Il2CppType* t) { return reinterpret_cast<const Signature*>(t)->type; };
    il2cpp::il2cpp_type_is_byref = [](const Il2CppType* t) { return reinterpret_cast<const Signature*>(t)->byref; };
    auto accepts = [](int i) { return anim::cached_on_animator_ik(reinterpret_cast<Il2CppClass*>(&signatures[i])); };
    expect(!accepts(0) && !accepts(1) && accepts(2) && accepts(3), "OnAnimatorIK rejects string and ref int");
    il2cpp::il2cpp_class_get_parent = nullptr;
    il2cpp::il2cpp_class_get_methods = nullptr;
    il2cpp::il2cpp_method_is_instance = nullptr;
    il2cpp::il2cpp_method_get_name = nullptr;
    il2cpp::il2cpp_method_get_param_count = nullptr;
    il2cpp::il2cpp_method_get_return_type = nullptr;
    il2cpp::il2cpp_method_get_param = nullptr;
    il2cpp::il2cpp_type_get_type = nullptr;
    il2cpp::il2cpp_type_is_byref = nullptr;
}

void test_human_layers() {
    auto clip = [](float sign, bool additive = false) {
        auto d = std::make_shared<anim::ClipData>();
        auto curve = [&](uint32_t attr, float v, float end) {
            anim::Binding b;
            b.type_id = int32_t(ClassID::Animator);
            b.attribute = attr;
            b.custom_type = anim::kCustomAnimatorMuscle;
            b.first_curve = d->streamed_count;
            d->bindings.push_back(b);
            add_streamed_curve(*d, {{0,v}, {1,end}}, true);
        };
        curve(0, 0, 1);
        curve(4, 0, .0001f);
        curve(6, 1, 1);
        if (sign) {
            curve(28, .25f, .25f);
            for (uint32_t q : {10u, 31u}) {
                // Sparse, out of order RootQ and left hand GoalQ.
                if (additive) {
                    curve(q+3, 1, .5f);
                    curve(q, 0, .8660254f);
                } else {
                    curve(q+3, sign*.8f, sign*.8f);
                    curve(q+1, sign*.6f, sign*.6f);
                }
            }
        }
        return make_clip("HumanLayer", 1, false, d);
    };
    auto* base = clip(1);
    auto* flipped = clip(-1);
    auto* empty = clip(0);
    auto* delta = clip(1, true);
    anim::StateMachine lower, over, add;
    lower.states = {state("Base", 0), state("Flip", 1), state("Empty", 2), state("Mix", 0)};
    anim::BlendNode node, left, right;
    node.type = anim::kBlend1D;
    node.param_x = h("Mix");
    node.children = {1, 2};
    node.thresholds = {0, 1};
    left.clip_index = 0;
    right.clip_index = 1;
    lower.states[3].blend_trees[0].nodes = {node, left, right};
    over.states = {state("Override", 1)};
    add.states = {state("Add", 3)};
    anim::Layer replace, plus;
    replace.state_machine = 1;
    plus.state_machine = 2;
    plus.blending = anim::kLayerAdditive;
    replace.default_weight = plus.default_weight = 0;
    auto* ctrl = make_ctrl({base, flipped, empty, delta}, {{h("Mix"), anim::kParamFloat, .5f}},
                           {lower, over, add}, {anim::Layer{}, replace, plus});
    Avatar avatar;
    avatar.data.body.assign(25, -1);
    avatar.data.body[0] = 0;
    avatar.data.body[anim::native_bone(17)] = 1;
    avatar.data.skeleton.ids = {h("Hip"), h("Hand")};
    avatar.data.human.nodes = {{-1,-1}, {-1,-1}};
    avatar.data.scale = INFINITY;
    expect(!avatar.data.is_human(), "infinite avatar scale rejected");
    avatar.data.scale = 1;
    auto* a = make_animator("Layers", ctrl);
    auto* root = a->game_object->transform();
    auto* hip = make_go("Hip", root)->transform();
    auto* end = make_go("Hand", root)->transform();
    end->set_local_position({2,0,0});
    end->set_local_rotation({.6f,0,0,.8f});
    a->set_avatar(&avatar);
    anim::update_one(a, 0);
    auto* rig = anim::human_rig(a);
    expect(rig->joints[17].transform == end, "hand goal maps to a live joint");
    auto pose = [&] { return near(hip->local_rotation.y, .6f) && near(std::fabs(rig->values[32]), .6f); };
    anim::cross_fade(a, h("Flip"), 1, 0, 0, 0, true);
    anim::update_one(a, 0);
    anim::update_one(a, .5f);
    expect(pose(), "antipodal RootQ and GoalQ crossfade on the short arc");
    anim::play(a, h("Mix"), 0, 0, false);
    anim::update_one(a, 0);
    expect(pose(), "antipodal blend tree preserves RootQ and GoalQ");
    anim::play(a, h("Base"), 0, 0, false);
    anim::set_layer_weight(a, 1, .5f);
    anim::update_one(a, 0);
    expect(pose(), "antipodal partial override preserves RootQ and GoalQ");
    anim::set_layer_weight(a, 1, 0);
    anim::set_layer_weight(a, 2, .25f);
    anim::update_one(a, 1);
    expect(near(hip->local_rotation.x, .8f * std::sin(.2617994f)) &&
           near(hip->local_rotation.z, -.6f * std::sin(.2617994f)) &&
           near(rig->values[33], hip->local_rotation.z), "additive layer composes a quarter of the relative turn");
    anim::set_layer_weight(a, 2, 0);
    anim::play(a, h("Flip"), 0, 0, false);
    anim::update_one(a, 0);
    anim::cross_fade(a, h("Empty"), 1, 0, 0, 0, true);
    anim::update_one(a, 0);
    anim::update_one(a, .5f);
    expect(near(hip->local_rotation.y, .31622777f), "Write Defaults aligns identity with negative-w RootQ");
    anim::update_one(a, .5f);
    auto fallback = [&] {
        anim::begin_ik(a, *rig);
        return !rig->present[28] && !rig->present[32] && near(rig->goals[2].position.x, 2) &&
               near(rig->goals[2].rotation.x, .6f);
    };
    expect(fallback(), "unkeyed state uses the current hand transform for both IK goals");
    anim::play(a, h("Base"), 0, 0, false);
    anim::update_one(a, 0);
    expect(rig->present[28] && rig->present[32], "authored IK goal is present again");
    anim::write_defaults(a);
    expect(fallback(), "explicit Write Defaults does not author an IK goal");

    PlayableDirector director;
    auto timeline = [&](Animator* target) {
        anim::set_timeline_pose(target, director.instance_id,
                                {{{base->instance_id, 0, .5f}, {flipped->instance_id, 0, .5f}}});
        anim::apply_timeline_now(target);
    };
    timeline(a);
    expect(pose(), "Timeline applies humanoid pose over controller");
    anim::prune_timeline_clips(a, director.instance_id, {});
    anim::release_timeline(a, director.instance_id);
    anim::write_defaults(a);
    expect(near(hip->local_rotation.w, 1), "retiring Timeline slots preserves neutral controller RootQ");
    auto* cutscene = make_animator("Cutscene", nullptr);
    auto* cut_hip = make_go("Hip", cutscene->game_object->transform())->transform();
    cutscene->set_avatar(&avatar);
    timeline(cutscene);
    expect(near(cut_hip->local_rotation.y, .6f), "controllerless Timeline creates a rig and rotates the hip");
    anim::release_timeline(cutscene, director.instance_id);
    player::destroy_immediate(cutscene->game_object);

    auto* parent = make_animator("Parent", nullptr);
    root->set_parent(parent->game_object->transform(), false);
    auto driven = std::make_shared<anim::ClipData>();
    anim::Binding rotation;
    rotation.type_id = 4;
    rotation.attribute = anim::kTransformRotation;
    rotation.path = h("Layers/Hip");
    rotation.curves = 4;
    driven->bindings.push_back(rotation);
    driven->constants = {.6f,0,0,.8f};
    auto* claimed = make_clip("Claim", 1, false, driven);
    anim::set_timeline_pose(parent, director.instance_id, {{{claimed->instance_id, 0, 1}}});
    step(1, 0);
    expect(near(hip->local_rotation.x, .6f), "ancestor Timeline keeps its claim on a humanoid bone");
    anim::release_timeline(parent, director.instance_id);
    step(1, 0);
    expect(near(hip->local_rotation.y, .6f), "stationary rig resumes writing when the claim expires");
    root->set_parent(nullptr, false);
    player::destroy_immediate(parent->game_object);
    delete claimed;

    a->apply_root_motion = true;
    anim::rebind(a);
    anim::set_layer_weight(a, 1, .5f);
    anim::update_one(a, 0);
    anim::update_one(a, .5f);
    const auto dq = anim::delta_rotation(a);
    expect(near(anim::delta_position(a).x, .5f) && near(dq.y, .00005f, 1e-7f),
           "upper override blends root motion instead of summing it");
    expect(dq.w == 1 && near(root->rotation().y, .00005f, 1e-7f), "slow root rotation survives rounded w");
    auto builtin = reinterpret_cast<void (*)(intptr_t)>(
        icalls::registered_for_test("UnityEngine.Animator::ApplyBuiltinRootMotion_Injected(System.IntPtr)"));
    if (builtin) builtin(intptr_t(a));
    expect(builtin && near(root->position().x, 1) && near(root->rotation().y, .0001f, 1e-7f),
           "ApplyBuiltinRootMotion applies translation and slow rotation");
    player::destroy_immediate(a->game_object);
    delete ctrl;
    // Only MotionT/MotionQ curves, no Avatar and no Transform-position binding.
    anim::StateMachine generic_sm;
    generic_sm.states = {state("Travel", 0)};
    auto* generic_ctrl = make_ctrl({empty}, {}, {generic_sm}, {anim::Layer{}});
    auto* generic = make_animator("Generic", generic_ctrl);
    generic->apply_root_motion = true;
    anim::update_one(generic, 0);
    anim::update_one(generic, .5f);
    expect(near(anim::delta_position(generic).x, .5f) &&
           near(generic->game_object->transform()->position().x, .5f) &&
           near(anim::delta_rotation(generic).y, .00005f, 1e-7f),
           "generic Animator samples MotionT and MotionQ without humanoid retargeting");
    const auto position = generic->game_object->transform()->position();
    anim::update_one(generic, 0);
    anim::update_one(generic, 0);
    expect(near(anim::delta_position(generic).x, 0) && near(anim::delta_rotation(generic).y, 0)
               && near(generic->game_object->transform()->position().x, position.x),
           "repeated zero-time updates do not repeat generic motion");
    player::destroy_immediate(generic->game_object);
#ifdef RADICAL_PHYSICS3D
    auto* turning = make_animator("DynamicTurn", generic_ctrl);
    auto* body = new physics3d::Rigidbody();
    body->dynamics.use_gravity = false;
    turning->game_object->add_component(body);
    turning->apply_root_motion = true;
    anim::update_one(turning, 0);
    for (int i = 0; i < 2; ++i) anim::update_one(turning, .25f);
    expect(body->move_rotation && near(body->move_rotation->y, .000025f, 1e-7f) &&
               near(turning->game_object->transform()->rotation().y, 0, 1e-7f),
           "two render updates before physics queue only the latest root rotation");
    // A subsequent identity root rotation before the next physics step must overwrite
    // the previously queued move_rotation rather than leaving the old turn pending.
    auto* still_clip = make_clip("Still", 1, true, std::make_shared<anim::ClipData>());
    anim::StateMachine turn_or_still_sm;
    turn_or_still_sm.states = {state("Turn", 0), state("Still", 1)};
    auto* turn_or_still_ctrl = make_ctrl({empty, still_clip}, {}, {turn_or_still_sm}, {anim::Layer{}});
    anim::set_controller(turning, turn_or_still_ctrl);
    body->move_rotation.reset();
    anim::update_one(turning, 0);
    anim::update_one(turning, .25f);
    expect(body->move_rotation && near(body->move_rotation->y, .000025f, 1e-7f),
           "nonzero root rotation queues move_rotation before physics");
    anim::play(turning, int32_t(h("Still")), 0, 0, false);
    anim::update_one(turning, .25f);
    expect(body->move_rotation && near(body->move_rotation->y, 0, 1e-7f) &&
               near(body->move_rotation->w, 1, 1e-7f),
           "identity root rotation before physics overwrites previously queued move_rotation");
    player::destroy_immediate(turning->game_object);
    delete turn_or_still_ctrl;
    delete still_clip;
#endif
    delete generic_ctrl;
    for (auto* c : {base, flipped, empty, delta}) delete c;
}

void test_extracted_root_yaw() {
    // The body pitches at the start, then yaws and rolls. A forward step
    // must stay in the ground plane even though the starting pose leans.
    anim::ClipData clip;
    clip.extracted_root_curves = true;
    clip.bake_rotation = clip.bake_xz = false;
    clip.dense_count = 5;
    clip.dense_frames = 2;
    clip.dense_rate = 1;
    clip.dense = {0, .6f, 0, 0, .8f,  1, .36f, .48f, .48f, .64f};
    for (int i = 0; i < 5; ++i) clip.motion_curves[i+2] = i;
    anim::Contribution c{};
    c.data = &clip;
    c.nt = c.length = 1;
    Vector3 dp{};
    Quaternion dq{0,0,0,1};
    anim::human_motion(c, 1, 1, dp, dq);
    expect(near(dp.x, 0) && near(dp.y, 0) && near(dp.z, 1) &&
           near(dq.x, 0) && near(dq.y, .6f) && near(dq.z, 0) && near(dq.w, .8f),
           "extracted RootQ keeps the root upright and forward displacement planar");
    c.loop = true;
    c.prev_nt = 1;
    c.nt = 0;
    dp = {};
    dq = {0,0,0,1};
    anim::human_motion(c, 1, 1, dp, dq);
    expect(near(dp.y, 0) &&
           near(dq.x, 0) && near(dq.y, -.6f) && near(dq.z, 0) && near(dq.w, .8f),
           "reverse loop uses the same extracted yaw at the seam");
    c.loop = false;
    c.prev_nt = 0;
    c.nt = 1;
    clip.extracted_root_curves = false;
    dp = {};
    dq = {0,0,0,1};
    anim::human_motion(c, 1, 1, dp, dq);
    expect(near(dp.y, .96f) && near(dp.z, .28f) &&
           near(dq.x, -.096f) && near(dq.y, .672f) && near(dq.z, .096f) && near(dq.w, .728f),
           "explicit MotionQ retains three-axis rotation and displacement");
}

void test_humanoid_model_space() {
    Avatar avatar;
    auto& d = avatar.data;
    d.human.nodes = {{-1, -1}, {0, -1}};
    d.body.assign(25, -1);
    d.body[0] = 0;
    d.body[anim::native_bone(17)] = 1;
    d.to_avatar = {2, 3};
    d.skeleton.nodes = {{-1, -1}, {0, -1}, {1, -1}, {2, -1}};
    d.skeleton.ids = {0, h("Rig"), h("Rig/Hips"), h("Rig/Hips/Hand")};
    d.names = {0, h("Rig"), h("Hips"), h("Hand")};
    auto* a = make_animator("Actor", nullptr);
    auto* model = make_go("Model", a->game_object->transform())->transform();
    auto* armature = make_go("Rig", model)->transform();
    auto* hips = make_go("Hips", armature)->transform();
    auto* hand = make_go("Hand", hips);
    model->set_local_position({2, 3, 4});
    model->set_local_rotation({0, 0, .6f, .8f});
    armature->set_local_position({0, .25f, 0});
    a->set_avatar(&avatar);
    auto* rig = anim::human_rig(a);
    anim::apply_human(a, *rig);
    expect(near(hips->local_position.y, .75f) && near(hips->local_rotation.w, 1),
           "humanoid body keeps the model transform and compensates only for the imported armature");
    rig->present[28] = true;
    rig->values[28] = 1;
    anim::begin_ik(a, *rig);
    expect(near(rig->goals[2].position.x, 2.28f) && near(rig->goals[2].position.y, 3.96f),
           "humanoid goal tracks use the same model space as the body");
    d.names[1] = h("Other");
    anim::apply_human(a, *rig);
    expect(near(hips->position().x, 0) && near(hips->position().y, 1) && near(hips->rotation().w, 1),
           "an incomplete armature path leaves the pose relative to the Animator");
    d.skeleton.nodes[2].parent = -1;
    d.skeleton.ids[2] = 0;
    anim::apply_human(a, *rig);
    expect(near(hips->position().y, 1), "a root hip does not feed its previous pose back into RootT");
    // Destroying and flushing a mapped bone frees its Transform without advancing
    // anim_asset_retire_epoch(); human_rig() must validate via find_object() without UAF.
    expect(rig->joints[17].transform == hand->transform(), "hand bone mapped before destruction");
    const uint64_t asset_ep_before = anim_asset_retire_epoch();
    const uint64_t id_ep_before = instance_id_change_epoch();
    player::destroy_immediate(hand);
    flush_graveyard();
    expect(anim_asset_retire_epoch() == asset_ep_before && instance_id_change_epoch() == id_ep_before,
           "flushing a destroyed bone does not bump asset or id epochs");
    auto* rig_after = anim::human_rig(a);
    expect(rig_after == rig && rig_after->joints[17].transform == nullptr &&
               rig_after->joints[0].transform == hips,
           "human_rig safely remaps after a mapped bone is destroyed and flushed");
    anim::apply_human(a, *rig_after);
    expect(near(hips->position().y, 1), "apply_human remains valid after mapped bone flush");
    player::destroy_immediate(a->game_object);
}

void test_humanoid_ortho_culling() {
    auto data = std::make_shared<anim::ClipData>();
    anim::Binding muscle;
    muscle.type_id = int32_t(ClassID::Animator);
    muscle.custom_type = anim::kCustomAnimatorMuscle;
    muscle.attribute = 42;  // Spine Front-Back
    data->bindings.push_back(muscle);
    add_streamed_curve(*data, {{0, 0}, {1, 1}}, true);
    auto* clip = make_clip("Bend", 1, false, data);
    anim::StateMachine sm;
    sm.states = {state("Bend", 0)};
    auto* ctrl = make_ctrl({clip}, {}, {sm}, {anim::Layer{}});
    auto* a = make_animator("Actor", ctrl);
    a->culling_mode = 1;
    auto* model = make_go("Model", a->game_object->transform());
    auto* hips = make_go("Pelvis", model->transform());
    auto* spine = make_go("Spine", hips->transform())->transform();
    auto* skin = new render::SkinnedMeshRenderer();
    skin->set_custom_bounds({}, {1, 1, 1});
    model->add_component(skin);
    Avatar avatar;
    auto& d = avatar.data;
    d.human.nodes = {{-1, -1}, {0, 0}};
    d.human.axes.emplace_back().max.z = 1;
    d.body.assign(25, -1);
    d.body[0] = 0;
    d.body[7] = 1;
    d.skeleton.ids = {h("Pelvis"), h("Pelvis/Spine")};
    d.names = {h("Pelvis"), h("Spine")};
    a->set_avatar(&avatar);

    // A camera pitched -90 degrees about X looks along +Y. The actor at the
    // origin is centered in the view despite being 20 units away in world Y.
    auto* camera = make_go("Camera", nullptr);
    auto* cam = new Camera();
    cam->orthographic = true;
    cam->orthographic_size = 3;
    camera->add_component(cam);
    camera->transform()->set_local_position({0, -20, 0});
    camera->transform()->set_local_rotation({-.70710678f, 0, 0, .70710678f});
    anim::update_one(a, .25f);
    const float first = spine->local_rotation.z;
    anim::update_one(a, .25f);
    expect(near(first, std::sin(.125f)) && near(spine->local_rotation.z, std::sin(.25f)),
           "tilted orthographic camera sees animated Humanoid behind a model wrapper");
    const float visible = spine->local_rotation.z;
    cam->far_clip = cam->near_clip;  // Side planes remain valid even for a tilted view.
    a->game_object->transform()->set_local_position({0, -20, 10});
    anim::update_one(a, .25f);
    expect(near(spine->local_rotation.z, visible),
           "CullUpdateTransforms skips Humanoid outside projected bounds even when world XY matches");
    // Unity 2020.3 exposes a culled humanoid's sampled pose when the camera
    // first sees it, before OnPreRender. The next animation pass still sees
    // that renderer even if the camera has since moved out of range.
    skin->update_when_offscreen = true;
    anim::update_one(a, .125f);
    anim::apply_newly_visible_humanoids();
    expect(near(spine->local_rotation.z, visible), "a hidden skinned pose stays deferred");
    skin->seen_frame = render::detail::g_visibility.frame;
    anim::apply_newly_visible_humanoids();
    expect(near(spine->local_rotation.z, std::sin(.4375f)), "first visible cull exposes the sampled pose");
    spine->set_local_rotation({0, 0, 0, 1});
    anim::apply_newly_visible_humanoids();
    expect(near(spine->local_rotation.z, 0), "a second camera does not replay the pose");
    anim::update_one(a, .125f);
    expect(near(spine->local_rotation.z, std::sin(.5f)), "a visible skin animates before the next cull");
    player::destroy_immediate(camera);
    player::destroy_immediate(a->game_object);
    delete ctrl;
    delete clip;
}

void test_humanoid() {
    auto clip = [](float start, float end) {
        auto d = std::make_shared<anim::ClipData>();
        auto curve = [&](uint32_t attr, float a, float b) {
            anim::Binding binding;
            binding.type_id = int32_t(ClassID::Animator);
            binding.attribute = attr;
            binding.custom_type = anim::kCustomAnimatorMuscle;
            binding.first_curve = d->streamed_count;
            d->bindings.push_back(binding);
            add_streamed_curve(*d, {{0, a}, {1, b}}, true);
        };
        curve(42, start, end);
        curve(43, start, end);
        curve(7, .2f, .2f);
        curve(8, .75f, .75f);
        curve(11, .6f, .6f);
        curve(13, .8f, .8f);
        curve(0, 0, 1);
        curve(137, .1f, .1f);
        curve(28, .75f, .75f);
        return make_clip("Pose", 1, false, d);
    };
    auto* base = clip(-.5f, -.5f);
    auto* upper = clip(.5f, 1.f);
    anim::StateMachine lower, over, add;
    lower.states = {state("A", 0), state("B", 1), state("Mix", 0)};
    anim::BlendNode node, left, right;
    node.type = anim::kBlend1D;
    node.param_x = h("Mix");
    node.children = {1, 2};
    node.thresholds = {0, 1};
    left.clip_index = 0;
    right.clip_index = 1;
    lower.states[2].blend_trees[0].nodes = {node, left, right};
    over.states = {state("Override", 1)};
    add.states = {state("Add", 1)};
    anim::Layer replace, plus;
    replace.state_machine = 1;
    replace.body_mask[0] = 1u << 1;
    plus.state_machine = 2;
    plus.blending = anim::kLayerAdditive;
    plus.body_mask[0] = 1u << 2;
    replace.default_weight = plus.default_weight = 0;
    auto* ctrl = make_ctrl({base, upper}, {{h("Mix"), anim::kParamFloat, .25f}},
                           {lower, over, add}, {anim::Layer{}, replace, plus});
    auto* a = make_animator("Human", ctrl);
    auto* root = a->game_object->transform();
    auto* hips = make_go("Pelvis", root)->transform();
    auto* spine = make_go("Torso", hips)->transform();
    auto* finger = make_go("Finger", spine)->transform();
    Avatar generic;
    a->set_avatar(&generic);
    expect(!anim::human_rig(a), "generic Avatar has no humanoid bindings");
    auto* avatar = new Avatar();
    auto& d = avatar->data;
    d.scale = 2;
    d.tdof = true;
    d.body.assign(25, -1);
    d.body[0] = 0;
    d.body[7] = 1;
    d.left = {2};
    d.skeleton.ids = {h("Pelvis/Torso"), h("Pelvis"), 0};
    d.names = {h("Torso"), h("Pelvis"), h("Finger")};
    d.human.nodes = {{-1, -1}, {0, 0}, {1, -1}};
    d.to_avatar = {1, 0, 2};
    d.human_pose.resize(3);
    d.human_pose[1].t = {0, .25f, 0};
    auto& axes = d.human.axes.emplace_back();
    axes.pre = {0, 0, .6f, .8f};
    axes.post = {0, 0, .6f, .8f};
    axes.sign.z = -1;
    axes.min.z = -1;
    axes.max.z = 1.5f;
    a->set_avatar(avatar);
    expect(anim::human_bone(a, 7) == spine && anim::human_bone(a, 24) == finger &&
           !anim::human_bone(a, -1) && !anim::human_bone(a, 55) && !anim::human_bone(a, 8),
           "humanoid resolves remapped paths, hand names, invalid and missing bones");
    expect(anim::native_bone(54) == 9 && anim::mono_bone(10) == 9 && anim::native_bone(24) == 25,
           "native HumanTrait inserts UpperChest after Chest");
    anim::update_one(a, 0);
    expect(near(spine->local_rotation.z, std::sin(.25f)), "negative muscle uses min, sign, pre and inverse post");
    expect(near(hips->local_position.x, .4f) && near(hips->local_position.y, 1.5f) &&
           near(hips->local_rotation.y, .6f) && near(hips->local_rotation.w, .8f),
           "RootT scales to avatar units and RootQ rotates the hips");
    expect(near(spine->local_position.x, .056f) && near(spine->local_position.y, .442f),
           "TDoF offsets the skeleton pose in the joint frame");
    auto* mapped = anim::human_rig(a);
    mapped->joints[7].axes.length = 123;
    Avatar unrelated;
    expect(set_instance_id(&unrelated, 12345678) && anim::human_rig(a)->joints[7].axes.length == 123 &&
           mapped->id_epoch == instance_id_change_epoch(), "unrelated ID changes validate without remapping joints");
    const auto version = spine->transform_version;
    anim::update_one(a, 0);
    expect(version == spine->transform_version, "unchanged muscle pose skips Transform writes");
    spine->set_local_rotation({0,0,0,1});
    anim::update_one(a, 0);
    expect(near(spine->local_rotation.z, std::sin(.25f)), "external bone edit invalidates write skip");
    anim::set_layer_weight(a, 1, 1);
    anim::set_layer_weight(a, 2, .5f);
    anim::update_one(a, .5f);
    auto* rig = anim::human_rig(a);
    expect(near(rig->values[42], .75f) && near(rig->values[43], -.375f) &&
           near(spine->local_rotation.z, -std::sin(.5625f)), "human mask splits override and additive muscle slots");
    anim::set_layer_weight(a, 1, 0);
    anim::set_layer_weight(a, 2, 0);
    anim::cross_fade(a, h("B"), 1, 0, 0, 0, true);
    anim::update_one(a, 0);
    anim::update_one(a, .5f);
    expect(near(rig->values[42], .125f), "crossfade blends before applying asymmetric limits");
    anim::play(a, h("Mix"), 0, 0, false);
    anim::update_one(a, 0);
    expect(near(rig->values[42], -.25f), "blend tree weights act in muscle space");
    a->apply_root_motion = true;
    anim::rebind(a);
    anim::play(a, h("A"), 0, 0, false);
    anim::update_one(a, 0);
    anim::update_one(a, .25f);
    expect(near(root->local_position.x, .5f) && near(anim::delta_position(a).x, .5f), "motion uses human scale");
    anim::write_defaults(a);
    expect(near(spine->local_rotation.z, 0) && near(hips->local_position.y, 2), "write defaults restores neutral muscles");

    anim::update_one(a, 0);
    anim::Layer mask;
    mask.body_mask[0] = mask.body_mask[2] = 0;
    mask.body_mask[1] = (1u << (60-32)) | (1u << (58-32));
    expect(anim::human_active(mask, 97) && anim::human_active(mask, 116) && !anim::human_active(mask, 117) &&
           anim::human_active(mask, 28) && !anim::human_active(mask, 35) && !anim::human_active(mask, 137),
           "controller body masks separate hand, finger and translation groups");
    for (int k = 0; k < 4; ++k) {
        const int id = k < 2 ? 1+k : 11+k;
        auto* joint = make_go("Upper", root)->transform();
        auto* middle = make_go("Lower", joint)->transform();
        auto* tip = make_go("End", middle)->transform();
        middle->set_local_position({1,0,0});
        tip->set_local_position({1,0,0});
        rig->joints[id].transform = joint;
        rig->joints[id+2].transform = middle;
        rig->joints[id+4].transform = tip;
        anim::begin_ik(a, *rig);
        auto& g = rig->goals[k];
        if (k == 2) expect(near(g.position.x, root->position().x + 1.5f), "hand goal comes from the clip");
        g.position = {root->position().x+1, 1, 0};
        g.rotation = {0,.6f,0,.8f};
        g.rotation_weight = g.position_weight = 1;
        const auto before = anim_write_epoch(AnimWriteDomain::Transform);
        anim::solve_ik(*rig);
        expect(rig->dirty && before == anim_write_epoch(AnimWriteDomain::Transform),
               "IK invalidates only this rig");
        expect(near(tip->position().x, g.position.x) && near(tip->position().y, 1) &&
               near(tip->position().z, 0) && near(std::fabs(tip->rotation().y), .6f),
               "analytic two-bone IK reaches target and applies world rotation");
    }
    auto* head = make_go("Head", root)->transform();
    rig->joints[10].transform = head;
    rig->look = {{root->position().x+1, 0, 0}, 1, 0, 1, 0, 0};
    anim::solve_ik(*rig);
    expect(near(rotate(head->rotation(), {0,0,1}).x, 1), "look-at turns head toward world position");
    auto* mirror = make_go("Mirror", root)->transform();
    mirror->local_scale = {-1,1,1};
    mirror->mark_transform_changed();
    head->set_parent(mirror, false);
    head->set_local_rotation({0,0,0,1});
    anim::solve_ik(*rig);
    expect(near(rotate(head->rotation(), {0,0,1}).x, 1), "look-at preserves mirrored parent rotation semantics");
    rig->look = {{0,0,1}, 1, 0, 1, 0, NAN};
    rig->goals[2].position.x = INFINITY;
    rig->goals[2].rotation.w = NAN;
    anim::solve_ik(*rig);
    expect(near(rotate(head->rotation(), {0,0,1}).x, 1) && anim::finite_rotation(rig->joints[17].transform->rotation()),
           "IK ignores nonfinite goals and clamp");
    rig = anim::human_rig(a);
    auto& joint = rig->joints[7];
    joint.axes.pre = joint.axes.post = {0,0,0,1};
    joint.axes.max.y = 3.14159265f;
    rig->values[42] = NAN;
    rig->values[43] = .99999f;
    anim::apply_human(a, *rig);
    const float before_pole = spine->local_rotation.y;
    rig->values[43] = 1.01f;
    anim::apply_human(a, *rig);
    expect(before_pole > .999f && near(spine->local_rotation.y, before_pole),
           "swing stays finite and continuous past the half-angle pole");
    auto set_pos = reinterpret_cast<void (*)(intptr_t,int32_t,Vector3*)>(icalls::registered_for_test(
        "UnityEngine.Animator::SetGoalPosition_Injected(System.IntPtr,UnityEngine.AvatarIKGoal,UnityEngine.Vector3&)"));
    auto set_weight = reinterpret_cast<void (*)(intptr_t,int32_t,float)>(icalls::registered_for_test(
        "UnityEngine.Animator::SetGoalWeightPosition_Injected(System.IntPtr,UnityEngine.AvatarIKGoal,System.Single)"));
    auto set_look = reinterpret_cast<void (*)(intptr_t,Vector3*)>(icalls::registered_for_test(
        "UnityEngine.Animator::SetLookAtPositionInternal_Injected(System.IntPtr,UnityEngine.Vector3&)"));
    Vector3 target{4,5,6};
    rig->goals[0] = {};
    rig->look = {};
    auto set = [&](float w) {
        set_pos(intptr_t(a), 0, &target);
        set_weight(intptr_t(a), 0, w);
        set_look(intptr_t(a), &target);
    };
    set(1);
    expect(!rig->goals[0].position.x && !rig->goals[0].position_weight && !rig->look.position.x,
           "IK setters ignore writes outside the callback");
    rig->in_ik = true;
    set(.5f);
    for (float bad : {NAN, INFINITY, -INFINITY}) {
        target.x = bad;
        set(bad);
    }
    rig->in_ik = false;
    expect(rig->goals[0].position.x == 4 && rig->goals[0].position_weight == .5f && rig->look.position.x == 4,
           "IK setters accept only finite inputs during the callback");
    player::destroy_immediate(finger->game_object);
    expect(!anim::human_bone(a, 24), "retired joint cannot be used before graveyard flush");
    flush_graveyard();
    expect(!anim::human_bone(a, 24), "retired joint cannot be used after graveyard flush");
    auto* replacement = make_go("Finger", spine)->transform();
    expect(anim::human_bone(a, 24) == replacement, "replacement joint resolves with a fresh identity");
    retire_object(avatar);
    flush_graveyard();
    expect(!a->avatar() && !anim::human_bone(a, 7), "retired Avatar invalidates the cached rig");
    anim::update_one(a, .1f);
    player::destroy_immediate(a->game_object);
    delete ctrl;
    delete base;
    delete upper;
}

void test_parameter_curves() {
    auto data = std::make_shared<anim::ClipData>();
    const uint32_t output = h("Output"), input = h("Input");
    data->bindings.push_back({0, output, int32_t(ClassID::Animator)});
    add_streamed_curve(*data, {{0, 4}, {1, 8}}, true);
    auto* ramp = make_clip("Ramp", 1, false, data);
    auto* gap = event_clip("Gap", 1, false, {});
    anim::StateMachine sm;
    sm.states = {state("Gap", 0), state("Ramp", 1), state("Hold", 0)};
    sm.states[2].write_defaults = false;
    auto* c = make_ctrl({gap, ramp}, {{output, anim::kParamFloat, 2}, {input, anim::kParamFloat}},
                        {sm}, {anim::Layer{}});
    auto* a = make_animator("First", c);
    auto* other = make_animator("Second", c);
    expect(anim::parameter_controlled_by_curve(a, output) && !anim::parameter_controlled_by_curve(a, input),
           "clip controls its float even before the first update and in an unkeyed state");
    anim::set_float(a, output, 19);
    anim::set_float(a, input, 7);
    expect(near(anim::get_float(a, output), 2) && near(anim::get_float(a, input), 7),
           "only ordinary parameters take script writes");
    auto sample = [&](const char* name, float time) {
        anim::play(a, h(name), 0, time, false);
        anim::update_one(a, 0);
        return anim::get_float(a, output);
    };
    expect(near(sample("Ramp", .25f), 5), "streamed parameter curve at quarter time");
    anim::set_float_damp(a, output, 23, .1f, .2f);
    expect(near(anim::get_float(a, output), 5) && near(anim::get_float(other, output), 2),
           "curve ignores damped writes and leaves other Animators alone");
    expect(near(sample("Hold", 0), 5), "Write Defaults off retains the curve value");
    expect(near(sample("Gap", 0), 2), "Write Defaults on restores the parameter default");
    anim::reset(a);
    expect(near(sample("Ramp", .5f), 6), "a cached binding writes to the fresh runtime");
    anim::cross_fade(a, h("Gap"), .5f, 0, 0, 0, true);
    anim::update_one(a, 0);
    anim::update_one(a, .25f);
    expect(near(anim::get_float(a, output), 4.5f), "transition blends the moving curve with the default");
    auto* swap = new RuntimeAnimatorController(ClassID::AnimatorOverrideController);
    swap->base_controller = c;
    swap->overrides.set_override(ramp, gap);
    anim::set_controller(a, swap);
    expect(near(anim::get_float(a, output), 2) && !anim::parameter_controlled_by_curve(a, output),
           "overriding the last curve releases control at the controller default");
    anim::set_float(a, output, 21);
    expect(near(sample("Ramp", .25f), 21), "a removed curve cannot overwrite a script value");
    swap->overrides.set_override(ramp, nullptr);
    expect(anim::parameter_controlled_by_curve(a, output) && near(sample("Ramp", .25f), 5),
           "restoring an override restores curve control");
    // Depth-3 override chain (swap2 -> swap -> c): intermediate override mutations release and restore control.
    auto* swap2 = new RuntimeAnimatorController(ClassID::AnimatorOverrideController);
    swap2->base_controller = swap;
    anim::set_controller(a, swap2);
    expect(anim::parameter_controlled_by_curve(a, output) && near(sample("Ramp", .25f), 5),
           "depth-3 override chain inherits curve control");
    swap->overrides.set_override(ramp, gap);
    expect(near(anim::get_float(a, output), 2) && !anim::parameter_controlled_by_curve(a, output),
           "depth-3 intermediate override releases curve control at authored default");
    anim::set_float(a, output, 33);
    expect(near(sample("Ramp", .25f), 33), "depth-3 removed curve leaves script value intact");
    swap->overrides.set_override(ramp, nullptr);
    expect(anim::parameter_controlled_by_curve(a, output) && near(sample("Ramp", .25f), 5),
           "depth-3 clearing intermediate override restores curve control");

    // Runtime-created legacy clip mutated via SetCurve / ClearCurves keeps Tier-1 param_curve_hashes in sync.
    auto* rt_clip = new AnimationClip();
    rt_clip->name = "RuntimeParamCurve";
    rt_clip->legacy = true;
    rt_clip->runtime_created = true;
    NativeAnimationCurve nc;
    nc.keys = {{0.0f, 3.0f, 0.0f, 0.0f}, {1.0f, 9.0f, 0.0f, 0.0f}};
    rt_clip->set_curve("", int32_t(ClassID::Animator), nullptr, "Output", &nc);
    swap->overrides.set_override(ramp, rt_clip);
    expect(anim::parameter_controlled_by_curve(a, output) && !anim::set_float(a, output, 77),
           "runtime SetCurve Animator parameter curve is detected");
    rt_clip->clear_curves();
    expect(!anim::parameter_controlled_by_curve(a, output) && near(anim::get_float(a, output), 2) &&
               anim::set_float(a, output, 44) && near(anim::get_float(a, output), 44),
           "runtime ClearCurves releases curve control at authored default");
    swap->overrides.set_override(ramp, nullptr);

    player::destroy_immediate(a->game_object);
    player::destroy_immediate(other->game_object);
    delete rt_clip;
    delete swap2;
    delete swap;
    delete c;
    delete gap;
    delete ramp;
}

void test_skeleton_masks() {
    auto motion = [](float from, float to) {
        auto d = std::make_shared<anim::ClipData>();
        for (const char* path : {"Body", "Body/Tip", "Body/Other"}) {
            anim::Binding b;
            b.path = h(path);
            b.type_id = 4;
            b.attribute = anim::kTransformPosition;
            b.curves = 3;
            b.first_curve = d->streamed_count;
            d->bindings.push_back(b);
            add_streamed_curve(*d, {{0, from}, {1, to}}, true);
            add_streamed_curve(*d, {{0, 0}}, false);
            add_streamed_curve(*d, {{0, 0}}, false);
        }
        return make_clip("Pose", 1, false, d);
    };
    auto* base = motion(2, 2);
    auto* upper = motion(8, 16);
    anim::StateMachine lower, replace, add;
    lower.states = {state("Lower", 0)};
    anim::State empty;
    empty.name_hash = h("Empty");
    replace.states = {state("Replace", 1), empty};
    add.states = {state("Add", 1), empty};
    // Reuse one clip on two layers with different masks. Filtering its shared slot map would
    // lose the sibling that only the additive layer selects.
    anim::Layer over, plus;
    over.state_machine = 1;
    over.skeleton_mask = std::vector<uint32_t>{h("Body/Tip")};
    plus.state_machine = 2;
    plus.blending = anim::kLayerAdditive;
    plus.skeleton_mask = std::vector<uint32_t>{h("Body/Other")};
    auto* controller = make_ctrl({base, upper}, {}, {lower, replace, add}, {anim::Layer{}, over, plus});
    auto* root = make_go("Rig", nullptr);
    auto* body = make_go("Body", root->transform())->transform();
    auto* tip = make_go("Tip", body)->transform();
    auto* other = make_go("Other", body)->transform();
    auto* a = new Animator();
    root->add_component(a);
    a->controller = controller;
    anim::update_one(a, 0);
    anim::update_one(a, 0.5f);
    expect(near(body->local_position.x, 2), "masked parent retains the base position");
    expect(near(tip->local_position.x, 12), "override selects a child of an excluded parent");
    expect(near(other->local_position.x, 6), "additive mask selects only its own sibling");
    anim::cross_fade(a, h("Empty"), 1, 1, 0, 0, true);
    anim::cross_fade(a, h("Empty"), 1, 2, 0, 0, true);
    anim::update_one(a, 0);
    anim::update_one(a, 0.5f);
    expect(near(tip->local_position.x, 9), "empty state fades override to the underlying pose");
    expect(near(other->local_position.x, 6), "empty state fades the additive delta once");
    anim::set_layer_weight(a, 1, 0);
    anim::set_layer_weight(a, 2, 0);
    anim::update_one(a, 0);
    expect(near(tip->local_position.x, 2) && near(other->local_position.x, 2), "unmasked base resumes both paths");
    player::destroy_immediate(root);
    delete controller;

    anim::Layer none;
    none.skeleton_mask.emplace();
    auto* masked = make_ctrl({upper}, {}, {lower}, {none});
    auto* single = make_go("Single", nullptr);
    auto* excluded = make_go("Body", single->transform())->transform();
    auto* only = new Animator();
    single->add_component(only);
    only->controller = masked;
    anim::update_one(only, 0);
    expect(near(excluded->local_position.x, 0), "an all-excluded base mask differs from an absent mask");
    player::destroy_immediate(single);
    delete masked;
    delete upper;
    delete base;
}

void test_freeform_weights() {
    // Position-only counterpart of the serialized blend-freeform probe. Expected weights from Unity's
    // marker poses, including a point beyond the hull where the angular limit matters.
    const std::vector<Vector2> positions{{0, 0}, {1, 0}, {2, 0}, {0, 1}, {-1, 0}, {0, -2}, {0.8f, 0.9f}};
    std::vector<AnimationClip*> clips;
    for (size_t i = 0; i < positions.size(); ++i) clips.push_back(event_clip("Child", 1, true, {}));
    anim::StateMachine sm;
    for (auto type : {anim::kBlendFreeformDirectional2D, anim::kBlendFreeformCartesian2D}) {
        auto s = state(type == anim::kBlendFreeformDirectional2D ? "Directional" : "Cartesian", 0);
        auto& nodes = s.blend_trees[0].nodes;
        nodes.resize(1 + positions.size());
        nodes[0].type = type;
        nodes[0].param_x = h("X");
        nodes[0].param_y = h("Y");
        nodes[0].positions = positions;
        for (uint32_t i = 0; i < positions.size(); ++i) {
            nodes[0].children.push_back(i + 1);
            nodes[i + 1].clip_index = i;
        }
        sm.states.push_back(std::move(s));
    }
    auto* c = make_ctrl(clips, {param("X", anim::kParamFloat), param("Y", anim::kParamFloat)}, {sm}, {anim::Layer{}});
    auto* a = make_animator("freeform", c);
    auto check = [&](const char* name, float x, float y, std::vector<float> expected, const char* what) {
        anim::set_float(a, int32_t(h("X")), x);
        anim::set_float(a, int32_t(h("Y")), y);
        anim::play(a, int32_t(h(name)), 0, 0, false);
        std::vector<anim::ClipWeight> weights;
        anim::clip_weights(a, 0, false, weights);
        size_t j = 0;
        for (size_t i = 0; i < expected.size(); ++i) {
            if (expected[i] == 0) continue;
            if (j >= weights.size() || weights[j].clip != clips[i] || !near(weights[j].weight, expected[i], 1e-6f))
                return expect(false, what);
            ++j;
        }
        expect(j == weights.size(), what);
    };
    check("Directional", 0, 0, {1}, "directional origin selects only the centre");
    check("Directional", 1.5f, 0, {0, .44942868f, .44942868f, 0, 0, 0, .10114268f},
          "directional aligned radii also admit a neighboring direction");
    check("Directional", .375f, -.375f, {.43954656f, .37363568f, 0, 0, 0, .18681780f},
          "the centre uses the input direction against unequal radii");
    check("Directional", -2.5f, -2.5f, {0, 0, 0, 0, .20154138f, .79845870f},
          "directional extrapolation limits influence by angle");
    check("Cartesian", 1.5f, 0, {0, .5f, .5f}, "Cartesian aligned children interpolate linearly");
    check("Cartesian", .25f, .5f, {.30588233f, .15294117f, 0, .30588233f, 0, 0, .23529409f},
          "Cartesian gradient bands leave four contributing clips");
    player::destroy_immediate(a->game_object);
    delete c;
    for (auto* clip : clips) delete clip;
}

uint32_t current_state(Animator* a, int32_t layer = 0) {
    anim::StateInfo info;
    return anim::state_info(a, layer, false, &info) ? uint32_t(info.short_name_hash) : 0;
}

uint32_t next_state(Animator* a, int32_t layer = 0) {
    anim::StateInfo info;
    return anim::state_info(a, layer, true, &info) ? uint32_t(info.short_name_hash) : 0;
}

// A registered float property whose setter plays a script's part: OnEnable replacing the Animator's controller (and
// with it its runtime) or calling Animator.Update in the middle of the Animator's own writes.
float g_probe = 0;
int g_mischief = 0;  // 1: replace the controller; 2: a nested Update, then replace the controller
Animator* g_victim = nullptr;
RuntimeAnimatorController* g_other = nullptr;
float probe_get(Component*) { return g_probe; }
void probe_set(Component*, float v) {
    g_probe = v;
    const int m = g_mischief;
    g_mischief = 0;
    if (m == 2) anim::update_one(g_victim, 0.1f);
    if (m) anim::set_controller(g_victim, g_other);
}

bool same_rotation(Quaternion q, Quaternion r) {
    return near(q.x, r.x) && near(q.y, r.y) && near(q.z, r.z) && near(q.w, r.w);
}

void test_constant_euler() {
    using Pose = std::vector<Quaternion>;
    auto sample = [](bool constant, bool loop, bool correct, bool layered, bool additive) {
        auto data = std::make_shared<anim::ClipData>();
        auto base = std::make_shared<anim::ClipData>();
        auto* root = make_go("Rig", nullptr);
        std::vector<Transform*> joints;
        std::vector<anim::CurveEndpoints> endpoints;
        for (uint8_t order = 0; order < 6; ++order) {
            const std::string name = "Joint" + std::to_string(order);
            joints.push_back(make_go(name.c_str(), root->transform())->transform());
            anim::Binding b;
            b.path = h(name.c_str());
            b.type_id = 4;
            b.attribute = anim::kTransformEuler;
            b.custom_type = order;
            b.curves = 3;
            b.first_curve = 3 * order;
            data->bindings.push_back(b);
            base->bindings.push_back(b);
            base->constants.insert(base->constants.end(), {35.f, -42.f, 11.f});
            for (float angle : {-15.93f, 79.484f, 165.927f}) {
                if (constant) data->constants.push_back(angle);
                else add_streamed_curve(*data, {{0, angle}, {1, angle}}, true);
                endpoints.push_back({angle, correct ? angle + 15.f : angle});
            }
        }
        auto* clip = make_clip("Rotate", 1, true, data);
        auto* rest = make_clip("Rest", 1, true, base);
        if (loop) {
            data->loop_blend = true;
            data->prepare_loop_pose(endpoints);
        }
        data->ensure_meta();
        expect(data->constant_eulers.size() == (constant ? 6u : 0u), "cache only complete constant Euler triples");
        anim::StateMachine lower, upper;
        lower.states = {state("Lower", layered ? 1 : 0)};
        upper.states = {state("Upper", 0)};
        anim::Layer over;
        over.state_machine = 1;
        over.default_weight = .375f;
        if (additive) over.blending = anim::kLayerAdditive;
        auto* ctrl = layered ? make_ctrl({clip, rest}, {}, {lower, upper}, {anim::Layer{}, over})
                             : make_ctrl({clip}, {}, {lower}, {anim::Layer{}});
        std::const_pointer_cast<anim::ControllerData>(ctrl->data)->finalize();
        auto* a = new Animator();
        root->add_component(a);
        a->controller = ctrl;
        Pose pose;
        auto record = [&] {
            for (auto* joint : joints) pose.push_back(joint->local_rotation);
        };
        anim::update_one(a, 0);
        anim::update_one(a, .375f);
        record();
        if (!layered) {
            for (auto* joint : joints) joint->set_local_rotation({0, 0, 0, 1});
            clip->sample_animation(root, .375f, 1);
            record();
            for (auto* joint : joints) joint->set_local_rotation({0, 0, 0, 1});
            PlayableDirector director;
            anim::set_timeline_pose(a, director.instance_id, {{{clip->instance_id, .375f, 1}}});
            anim::apply_timeline_now(a);
            record();
            anim::release_timeline(a, director.instance_id);
        } else {
            anim::set_layer_weight(a, 1, 1);
            anim::update_one(a, .125f);
            record();
        }
        player::destroy_immediate(root);
        delete ctrl;
        delete rest;
        delete clip;
        return pose;
    };
    for (int mode = 0; mode < 3; ++mode) {
        for (int loop = 0; loop < 3; ++loop) {
            const Pose cached = sample(true, loop != 0, loop == 2, mode != 0, mode == 2);
            const Pose streamed = sample(false, loop != 0, loop == 2, mode != 0, mode == 2);
            expect(cached.size() == streamed.size() &&
                       !std::memcmp(cached.data(), streamed.data(), cached.size() * sizeof(Quaternion)),
                   mode == 0 ? "constant and streamed Euler match in Animator, SampleAnimation and Timeline"
                   : mode == 1 ? "constant and streamed Euler match for partial and full overrides"
                               : "constant and streamed Euler match for partial and full additive layers");
        }
    }
    anim::ClipData d;
    anim::Binding b;
    b.type_id = 4;
    b.attribute = anim::kTransformEuler;
    b.curves = 3;
    d.bindings = {b};
    d.constants = {10, 20, 30};
    d.ensure_meta();
    d.constants = {20, 30};
    add_streamed_curve(d, {{0, 5}, {1, 10}}, true);
    d.ensure_meta();
    expect(d.constant_eulers.empty() && d.euler_index.empty(), "metadata rebuild clears a now mixed Euler triple");
}

void test_euler_layers() {
    anim::Binding b;
    b.type_id = 4;
    b.path = h("Joint");
    b.attribute = anim::kTransformEuler;
    b.curves = 3;
    for (bool quat : {false, true}) {
        anim::ClipData d;
        auto first = b, second = b;
        if (quat) {
            first.attribute = anim::kTransformRotation;
            first.curves = 4;
        }
        second.first_curve = first.curves;
        second.custom_type = 4;
        d.bindings = {first, second};
        d.constants.resize(first.curves + 3);
        d.ensure_meta();
        expect(d.has_duplicate_slot_keys, "rotation order does not distinguish Transform slots");
    }

    auto clip = [&](const char* name, uint8_t order, bool moving) {
        auto d = std::make_shared<anim::ClipData>();
        b.custom_type = order;
        d->bindings = {b};
        if (moving) {
            for (float angle : {90.f, 0.f, 90.f})
                add_streamed_curve(*d, {{0, 0}, {1, angle}}, true);
        } else {
            d->constants = {90, 0, 90};
        }
        return make_clip(name, 1, false, d);
    };
    auto* xyz = clip("XYZ", 0, false);
    auto* zxy = clip("ZXY", 4, false);
    auto* dx = clip("TurnXYZ", 0, true);
    auto* dz = clip("TurnZXY", 4, true);
    auto mix = [](uint32_t index) {
        auto s = state("Mix", index);
        anim::BlendNode node, left, right;
        node.type = anim::kBlend1D;
        node.param_x = h("Weight");
        node.children = {1, 2};
        node.thresholds = {0, 1};
        left.clip_index = index;
        right.clip_index = index + 1;
        s.blend_trees[0].nodes = {node, left, right};
        return s;
    };
    anim::StateMachine lower, upper, delta;
    lower.states = {state("XYZ", 0), state("ZXY", 1), mix(0)};
    upper.states = {state("Override", 1)};
    delta.states = {state("Turn", 2), mix(2)};
    anim::Layer over, add;
    over.state_machine = 1;
    add.state_machine = 2;
    add.blending = anim::kLayerAdditive;
    over.default_weight = add.default_weight = 0;
    auto* ctrl = make_ctrl({xyz, zxy, dx, dz}, {{h("Weight"), anim::kParamFloat, .5f}},
                           {lower, upper, delta}, {anim::Layer{}, over, add});
    std::const_pointer_cast<anim::ControllerData>(ctrl->data)->finalize();
    auto* root = make_go("Rig", nullptr);
    auto* joint = make_go("Joint", root->transform())->transform();
    const Quaternion x{.5f, .5f, .5f, .5f}, z{.5f, -.5f, .5f, .5f};
    const float u = 1 / std::sqrt(3.f);
    const Quaternion mid{u, 0, u, u};
    xyz->sample_animation(root, .5f, 1);
    expect(same_rotation(joint->local_rotation, x), "non-legacy SampleAnimation uses XYZ");
    joint->set_local_rotation({0, 0, 0, 1});
    auto* a = new Animator();
    a->controller = ctrl;
    root->add_component(a);
    a->ensure_initialized();
    auto check = [&](Quaternion expected, const char* label) {
        anim::update_one(a, 0);
        expect(same_rotation(joint->local_rotation, expected), label);
    };
    check(x, "XYZ entry");
    anim::play(a, h("Mix"), 0, 0, false);
    check(mid, "mixed-order blend tree");
    auto fast_order = [&](AnimationClip* clip, uint8_t order) {
        const auto& maps = a->runtime->fast_clip_maps;
        auto it = maps.find(clip->instance_id);
        if (it == maps.end() || it->second.binds.size() != 1) return false;
        const auto& entry = it->second.binds.front();
        return entry.mode == anim::AnimatorRuntime::FastBind::kRotEuler && entry.euler_order() == order;
    };
    expect(fast_order(xyz, 0) && fast_order(zxy, 4), "fast maps retain each clip's Euler order");
    anim::play(a, h("ZXY"), 0, 0, false);
    check(z, "ZXY state shares the XYZ slot");
    auto cache = a->bind_cache;
    player::set_active(root, false);
    step(1, .05f);
    expect(!a->runtime && cache && a->bind_cache == cache, "deactivation retains only the binding cache");
    player::set_active(root, true);
    check(x, "reactivation restores XYZ entry");
    expect(cache && a->bind_cache == cache, "mixed orders reuse the binding cache");
    anim::set_layer_weight(a, 1, 1);
    check(z, "full ZXY override");
    anim::set_layer_weight(a, 1, .5f);
    check(mid, "partial ZXY override");
    anim::set_layer_weight(a, 1, 0);
    anim::set_layer_weight(a, 2, .5f);
    anim::play(a, h("Turn"), 2, 1, false);
    const float v = 1 / std::sqrt(7.f);
    check(x * Quaternion{v, v, v, 2 * v}, "single additive XYZ delta");
    anim::play(a, h("Mix"), 2, 1, false);
    const float w = 1 / std::sqrt(6.f);
    check(x * Quaternion{w, 0, w, 2 * w}, "mixed additive Euler delta");
    player::destroy_immediate(root);
    retire_object(ctrl);
    for (auto* c : {xyz, zxy, dx, dz}) retire_object(c);
    flush_graveyard();
}

}  // namespace

RADICAL_TEST_MAIN() {
    for (float x : {0.f, 1e-12f, std::numeric_limits<float>::quiet_NaN(),
                    std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity(), FLT_MAX}) {
        float q[4] = {x, 0, 0, 0};
        anim::normalize_quat(q);
        expect(q[0] == 0 && q[1] == 0 && q[2] == 0 && q[3] == 1, "degenerate quaternion maps to identity");
    }
    float normal[4] = {0, 3, 0, -4};
    anim::normalize_quat(normal);
    expect(normal[0] == 0 && near(normal[1], .6f, 1e-6f) && normal[2] == 0 && near(normal[3], -.8f, 1e-6f),
           "quaternion normalization preserves sign");
    bool parity = true;
    for (int i = -90; i <= 90; ++i) {
        const float x = i * 7.125f, y = i * -3.25f, z = i * 17.75f;
        auto half = [](float angle) { return detmath::sincos(angle * unity_math::kDeg2Rad * .5f); };
        auto a = half(x), b = half(y), c = half(z);
        const Quaternion qx{a.s, 0, 0, a.c}, qy{0, b.s, 0, b.c}, qz{0, 0, c.s, c.c};
        const Quaternion ref[] = {qz * qy * qx, qy * qz * qx, qx * qz * qy,
                                  qz * qx * qy, qy * qx * qz, qx * qy * qz};
        for (uint8_t order = 0; order < 6; ++order) {
            const auto q = anim::euler_to_quat(order, x, y, z);
            const auto r = ref[order];
            parity &= q.x == r.x && q.y == r.y && q.z == r.z && q.w == r.w;
        }
    }
    expect(parity, "all Euler orders match grouped axis products exactly");
    test_constant_euler();
    test_euler_layers();
    // Unity player samples for the six serialized Transform Euler orders, rounded to 1e-5.
    const Quaternion orders[] = {
        {-.64145f, -.02818f, .76663f, .00536f}, {.61534f, -.02818f, .76663f, .18121f},
        {-.64145f, .18331f, .74493f, .00536f}, {-.64145f, -.02818f, .74493f, .18121f},
        {.61534f, .18331f, .76663f, .00536f},  {.61534f, .18331f, .74493f, .18121f},
    };
    for (int order : {0, 1, 2, 3, 4, 5, 6, 14, 255}) {
        const Quaternion q = anim::euler_to_quat(order, -15.93f, 79.484f, 165.927f);
        const Quaternion r = orders[order < 6 ? order : 4];
        for (bool constant : {false, true}) {
            anim::AnimatorRuntime::FastBind bind{};
            bind.flags = bind.pack(constant, order);
            expect(bind.is_const() == constant && bind.euler_order() == (order < 6 ? order : 4),
                   "packed Euler order clamps independently of constant flag");
        }
        expect(near(q.x, r.x, 6e-6f) && near(q.y, r.y, 6e-6f) &&
               near(q.z, r.z, 6e-6f) && near(q.w, r.w, 6e-6f), "serialized Euler curve order");
    }
    {
        anim::ClipData clip;
        clip.loop_time = true;
        clip.stop = 1;
        clip.constants.resize(3);
        anim::Binding b;
        b.type_id = 4;
        b.attribute = anim::kTransformEuler;
        b.curves = 3;
        clip.bindings.push_back(b);
        clip.prepare_loop_pose({{-15.93f, 30}, {79.484f, 60}, {165.927f, 90}});
        float end[] = {-.183013f, .5f, .5f, .683013f};
        clip.apply_loop_pose(0, 1, end);
        expect(near(end[0], orders[0].x) && near(end[1], orders[0].y) &&
               near(end[2], orders[0].z) && near(end[3], orders[0].w), "loop correction uses XYZ endpoints");
    }
    anim::set_event_observer_for_test(on_event);
    test_freeform_weights();
    test_skeleton_masks();
    test_parameter_curves();
    test_avatar_data();
    test_ik_signatures();
    test_human_layers();
    test_humanoid();
    test_extracted_root_yaw();
    test_humanoid_model_space();
    test_humanoid_ortho_culling();

    // The scene: root (Animator) / body (SpriteRenderer).
    GameObject* root = make_go("root", nullptr);
    GameObject* body = make_go("body", root->transform());
    auto* sr = new render::SpriteRenderer();
    body->add_component(sr);
    auto* sprite0 = new render::Sprite();
    auto* sprite1 = new render::Sprite();

    // Idle: loops over 1 s, swaps the body's sprite at 0.5 s, and has an event at 0.25 s.
    auto idle_data = std::make_shared<anim::ClipData>();
    {
        anim::Binding b;
        b.path = h("body");
        b.attribute = 0;
        b.type_id = 212;
        b.custom_type = anim::kCustomSpriteRenderer;
        b.is_pptr = true;
        b.first_curve = 0;
        idle_data->bindings.push_back(b);
        add_streamed_curve(*idle_data, {{0.0f, 0.0f}, {0.5f, 1.0f}}, false);
        idle_data->pptrs.resize(2);
        idle_data->pptr_ids = {sprite0->instance_id, sprite1->instance_id};
        idle_data->pptr_resolved = {1, 1};
        anim::Event e;
        e.time = 0.25f;
        e.function = "OnStep";
        e.message_options = 1;  // DontRequireReceiver: no scripts here
        idle_data->events.push_back(e);
    }
    AnimationClip* idle = make_clip("Idle", 1.0f, true, idle_data);

    // Run: half a second, holds the body's alpha at 0.5.
    auto run_data = std::make_shared<anim::ClipData>();
    {
        anim::Binding b;
        b.path = h("body");
        b.attribute = h("m_Color.a");
        b.type_id = 212;
        b.first_curve = 0;
        run_data->bindings.push_back(b);
        run_data->constants = {0.5f};
    }
    AnimationClip* run = make_clip("Run", 0.5f, false, run_data);

    auto* ctrl = new RuntimeAnimatorController(ClassID::AnimatorController);
    ctrl->clips = {idle, run};
    {
        auto d = std::make_shared<anim::ControllerData>();
        anim::Parameter go;
        go.hash = h("Go");
        go.type = anim::kParamTrigger;
        d->parameters.push_back(go);
        anim::Parameter speed;
        speed.hash = h("Speed");
        speed.type = anim::kParamFloat;
        d->parameters.push_back(speed);
        d->layers.push_back(anim::Layer{});
        anim::StateMachine sm;
        anim::State s_idle = state("Idle", 0);
        anim::Transition to_run;
        to_run.destination = 1;
        to_run.conditions.push_back({anim::kIf, h("Go"), 0, 0});
        s_idle.transitions.push_back(to_run);
        anim::State s_run = state("Run", 1);
        anim::Transition back;
        back.destination = 0;
        back.has_exit_time = true;
        back.exit_time = 1.0f;
        back.duration = 0.25f;
        back.fixed_duration = true;
        s_run.transitions.push_back(back);
        sm.states = {s_idle, s_run};
        // Blend: a 1D blend tree between Idle (Speed 0) and Run (Speed 1).
        anim::State s_blend;
        s_blend.name_hash = h("Blend");
        s_blend.blend_tree_index = {0};
        anim::BlendTree bt;
        anim::BlendNode n0;
        n0.type = anim::kBlend1D;
        n0.param_x = h("Speed");
        n0.children = {1, 2};
        n0.thresholds = {0.0f, 1.0f};
        anim::BlendNode l0, l1;
        l0.clip_index = 0;
        l1.clip_index = 1;
        bt.nodes = {n0, l0, l1};
        s_blend.blend_trees.push_back(bt);
        sm.states.push_back(s_blend);
        d->state_machines.push_back(sm);
        ctrl->data = std::move(d);
    }

    auto* a = new Animator();
    root->add_component(a);
    a->controller = ctrl;
    a->ensure_initialized();

    // 1. The default state, the sprite swap and the event.
    anim::StateInfo info;
    expect(anim::state_info(a, 0, false, &info) && uint32_t(info.short_name_hash) == h("Idle"),
           "the default state is current before the first update");
    step(1, 0.1f);
    expect(sr->sprite == sprite0, "sprite swap: the first sprite at 0.1 s");
    expect(g_events == 0, "no event before its time");
    step(2, 0.1f);  // 0.3 s
    expect(g_events == 1 && g_last_event == "OnStep", "the event fires when time crosses 0.25 s");
    step(3, 0.1f);  // 0.6 s
    expect(sr->sprite == sprite1, "sprite swap: the second sprite after 0.5 s");
    expect(g_events == 1, "the event fires once per crossing");
    step(6, 0.1f);  // 1.2 s: wrapped, the sprite is the first again
    expect(sr->sprite == sprite0, "sprite swap follows the loop");
    expect(g_events == 1, "no event between the loop wrap and 0.25 s");
    step(1, 0.1f);  // 1.3 s
    expect(g_events == 2, "the event fires again on the next loop");
    step(1, 1.0f);  // 2.3 s, one big step over 2.25
    expect(g_events == 3, "a step over a whole loop fires the event exactly once");
    expect(anim::state_info(a, 0, false, &info) && near(info.normalized_time, 2.3f, 1e-3f) && info.loop == 1,
           "normalizedTime runs on across loops");

    // 2. The trigger.
    expect(sr->color.a == 1.0f, "the alpha is its default before Run");
    anim::set_trigger(a, int32_t(h("Go")), true);
    expect(anim::get_bool(a, int32_t(h("Go"))), "SetTrigger sets the trigger");
    step(1, 0.1f);
    expect(anim::state_info(a, 0, false, &info) && uint32_t(info.short_name_hash) == h("Run"),
           "the trigger fires Idle -> Run");
    expect(!anim::get_bool(a, int32_t(h("Go"))), "the transition consumes the trigger");
    expect(near(sr->color.a, 0.5f), "Run's curve drives the alpha");
    step(1, 0.1f);
    expect(anim::state_info(a, 0, false, &info) && uint32_t(info.short_name_hash) == h("Run"),
           "a consumed trigger doesn't fire again");

    // 3. Exit time and a fixed-duration transition, then write defaults.
    step(1, 0.1f);  // Run at normalized 0.4 (0.2 s of 0.5)
    step(1, 0.2f);  // 0.8
    expect(!anim::is_in_transition(a, 0), "no transition before the exit time");
    step(1, 0.15f);  // 1.1: past exit time 1.0
    expect(anim::is_in_transition(a, 0), "the exit time starts Run -> Idle");
    anim::TransitionInfo ti;
    expect(anim::transition_info(a, 0, &ti) && ti.has_fixed_duration && near(ti.duration, 0.25f),
           "the transition reports its fixed duration");
    step(1, 0.1f);
    expect(anim::is_in_transition(a, 0) && sr->color.a > 0.5f && sr->color.a < 1.0f,
           "during the blend the alpha is between Run's and the default");
    step(2, 0.1f);
    expect(!anim::is_in_transition(a, 0) && anim::state_info(a, 0, false, &info) &&
               uint32_t(info.short_name_hash) == h("Idle"),
           "the transition completes after its duration");
    expect(near(sr->color.a, 1.0f), "write defaults: the alpha is back to its default in Idle");

    // 4. Play, CrossFade and a 1D blend tree.
    anim::play(a, int32_t(h("Run")), 0, 0.0f, false);
    expect(anim::state_info(a, 0, false, &info) && uint32_t(info.short_name_hash) == h("Run") && info.normalized_time == 0,
           "Play switches state at once");
    anim::cross_fade(a, int32_t(h("Idle")), 0.2f, 0, 0.0f, 0.0f, true);
    expect(anim::is_in_transition(a, 0), "CrossFadeInFixedTime starts a transition");
    anim::set_float(a, int32_t(h("Speed")), 0.25f);
    anim::play(a, int32_t(h("Blend")), 0, 0.0f, false);
    std::vector<anim::ClipWeight> cw;
    anim::clip_weights(a, 0, false, cw);
    expect(cw.size() == 2 && cw[0].clip == idle && near(cw[0].weight, 0.75f) && cw[1].clip == run &&
               near(cw[1].weight, 0.25f),
           "a 1D blend tree weighs its clips by the parameter");
    step(1, 0.1f);
    expect(near(sr->color.a, 0.75f * 1.0f + 0.25f * 0.5f), "the blend tree's weights blend the alpha");
    expect(!anim::has_state(a, 0, int32_t(h("Nope"))) && anim::has_state(a, 0, int32_t(h("Base Layer.Run"))),
           "HasState by short name and full path");

    // Loop Pose uses each contributing clip's own phase and endpoints before weighting.
    {
        auto make_fade = [&](bool corrected) {
            auto d = std::make_shared<anim::ClipData>();
            anim::Binding b;
            b.path = h("body");
            b.attribute = h("m_Color.a");
            b.type_id = 212;
            d->bindings.push_back(b);
            add_streamed_curve(*d, {{0, 0.25f}, {1, 0.75f}, {2, 0.75f}}, true);
            auto* clip = make_clip(corrected ? "Corrected" : "Uncorrected", 2, true, d);
            if (corrected) {
                d->prepare_loop_pose({});
                expect(d->loop_phase(1) == 0, "loop pose ignores missing endpoint data");
                d->prepare_loop_pose({{0.25f, 0.75f}});
            }
            return clip;
        };
        auto* blend_ctrl = new RuntimeAnimatorController(ClassID::AnimatorController);
        blend_ctrl->clips = {make_fade(true), make_fade(false)};
        auto data = std::make_shared<anim::ControllerData>();
        data->parameters.push_back({h("Weight"), anim::kParamFloat, 0.25f});
        data->layers.emplace_back();
        auto blend = state("LoopBlend", 0);
        anim::BlendNode node, left, right;
        node.type = anim::kBlend1D;
        node.param_x = h("Weight");
        node.children = {1, 2};
        node.thresholds = {0, 1};
        left.clip_index = 0;
        right.clip_index = 1;
        blend.blend_trees[0].nodes = {node, left, right};
        data->state_machines.emplace_back().states.push_back(blend);
        blend_ctrl->data = data;
        auto* actor = make_go("loop", nullptr);
        auto* sprite = new render::SpriteRenderer();
        make_go("body", actor->transform())->add_component(sprite);
        auto* animator = new Animator();
        actor->add_component(animator);
        animator->controller = blend_ctrl;
        animator->ensure_initialized();
        for (float nt : {0.5f, 1.5f, -0.5f}) {
            anim::play(animator, int32_t(h("LoopBlend")), 0, nt, false);
            anim::update_one(animator, 0);
            expect(near(sprite->color.a, 0.75f * 0.5f + 0.25f * 0.75f),
                   "loop pose corrects only the opted-in clip across positive and negative cycles");
        }
    }

    // 5. Root motion: a root position curve moving 2 units/s along x.
    GameObject* mover = make_go("mover", nullptr);
    auto move_data = std::make_shared<anim::ClipData>();
    {
        anim::Binding b;
        b.path = 0;
        b.attribute = anim::kTransformPosition;
        b.type_id = 4;
        b.curves = 3;
        b.first_curve = 0;
        move_data->bindings.push_back(b);
        add_streamed_curve(*move_data, {{0.0f, 0.0f}, {1.0f, 2.0f}}, true);
        add_streamed_curve(*move_data, {{0.0f, 0.0f}}, false);
        add_streamed_curve(*move_data, {{0.0f, 0.0f}}, false);
        move_data->has_root_curve = true;
        move_data->root_binding = 0;
    }
    AnimationClip* move = make_clip("Move", 1.0f, true, move_data);
    move_data->prepare_loop_pose({{0, 2}, {0, 0}, {0, 0}});
    expect(near(move_data->sample_curve(0, 0.5f), 1.0f), "loop pose preserves raw root displacement");
    auto* move_ctrl = new RuntimeAnimatorController(ClassID::AnimatorController);
    move_ctrl->clips = {move};
    {
        auto d = std::make_shared<anim::ControllerData>();
        d->layers.push_back(anim::Layer{});
        anim::StateMachine sm;
        sm.states.push_back(state("Move", 0));
        d->state_machines.push_back(sm);
        move_ctrl->data = std::move(d);
    }
    auto* ma = new Animator();
    mover->add_component(ma);
    ma->controller = move_ctrl;
    ma->apply_root_motion = true;
    step(5, 0.1f);
    const Vector3 p = mover->transform()->position();
    expect(near(p.x, 1.0f, 1e-3f) && near(p.y, 0.0f), "applyRootMotion moves the Transform by the curve's delta");
    expect(near(anim::delta_position(ma).x, 0.2f, 1e-3f) && near(anim::velocity(ma).x, 2.0f, 1e-2f),
           "deltaPosition and velocity report the last step's motion");
    step(10, 0.1f);  // across the loop: motion keeps accumulating
    expect(near(mover->transform()->position().x, 3.0f, 1e-2f), "root motion accumulates across loops");

    {
        auto travel = state("Travel", 0);
        anim::BlendNode mix, forward, reverse;
        mix.type = anim::kBlend1D;
        mix.param_x = h("Direction");
        mix.children = {1, 2};
        mix.thresholds = {0, 1};
        forward.clip_index = reverse.clip_index = 0;
        reverse.duration = -.5f;
        travel.blend_trees[0].nodes = {mix, forward, reverse};
        anim::StateMachine sm;
        sm.states = {travel};
        auto* ctrl = make_ctrl({move}, {param("Direction", anim::kParamFloat)}, {sm}, {anim::Layer{}});
        auto* a = make_animator("ReverseBlend", ctrl);
        a->apply_root_motion = true;
        anim::set_float(a, int32_t(h("Direction")), 1);
        anim::update_one(a, 0);
        anim::update_one(a, .125f);
        anim::StateInfo info{};
        expect(anim::state_info(a, 0, false, &info) && near(info.length, .5f) && near(info.normalized_time, .25f) &&
                   near(anim::delta_position(a).x, -.5f),
               "negative blend child rate reverses motion while the state clock advances");
        anim::set_float(a, int32_t(h("Direction")), .5f);
        anim::update_one(a, .125f);
        expect(near(anim::delta_position(a).x, 0), "opposing blend children cancel even when sharing a clip");
        player::destroy_immediate(a->game_object);
        delete ctrl;
    }

    {
        auto* parent = make_go("RotatedParent", nullptr);
        parent->transform()->set_local_rotation({-.70710683f, 0, 0, .70710683f});
        auto* a = make_animator("PausedMover", move_ctrl);
        a->apply_root_motion = true;
        auto* t = a->game_object->transform();
        t->set_parent(parent->transform(), false);
        t->set_local_position({0, 0, 1024});
        for (int i = 0; i < 10; ++i) anim::update_one(a, 0);
        expect(t->local_position.z == 1024 && t->local_position.y == 0,
               "zero root motion preserves local position under a rotated parent");
        anim::update_one(a, .1f);
        expect(near(t->local_position.x, .2f), "moving root motion resumes under a rotated parent");
        player::destroy_immediate(parent);
    }

#ifdef RADICAL_PHYSICS3D
    {
        auto* a = make_animator("DynamicMover", move_ctrl);
        auto* go = a->game_object;
        auto* body = new physics3d::Rigidbody();
        body->dynamics.use_gravity = false;
        go->add_component(body);
        a->apply_root_motion = true;
        anim::update_one(a, 0);
        anim::update_one(a, .1f);
        expect(near(body->velocity.linear.x, 2) && near(go->transform()->position().x, 0),
               "root motion drives dynamic body velocity without teleporting the Transform");
        body->velocity.linear = {0, 3, 4};
        anim::update_one(a, 0);
        expect(near(body->velocity.linear.y, 3), "zero-time evaluation preserves body velocity");
        anim::update_one(a, .1f);
        expect(near(body->velocity.linear.y, 3) && near(body->velocity.linear.z, 0),
               "idle axes drop lateral contact motion and preserve vertical velocity");
        go->transform()->set_rotation({.70710678f, 0, 0, .70710678f});
        body->velocity.linear = {0, 3, 4};
        anim::update_one(a, .1f);
        expect(near(body->velocity.linear.x, 2) && near(body->velocity.linear.y, 0) && near(body->velocity.linear.z, 4),
               "root velocity follows rotated animator up");
        go->transform()->set_rotation({0, 0, 0, 1});
        body->dynamics.kinematic = true;
        body->velocity.linear = {};
        anim::update_one(a, .1f);
        expect(near(go->transform()->position().x, .2f) && near(body->velocity.linear.x, 0),
               "kinematic root motion retains Transform movement");
        body->dynamics.kinematic = false;
        body->dynamics.use_gravity = true;
        anim::update_one(a, .1f);
        expect(near(go->transform()->position().x, .4f) && near(body->velocity.linear.x, 0),
               "gravity blending retains Transform movement");
        player::destroy_immediate(go);
    }
    {
        auto d = std::make_shared<anim::ClipData>();
        for (uint32_t i = 0; i < 4; ++i) {
            anim::Binding b;
            b.attribute = 3 + i;
            b.type_id = int(ClassID::Animator);
            b.custom_type = anim::kCustomAnimatorMuscle;
            b.first_curve = i;
            b.curves = 1;
            d->bindings.push_back(b);
            add_streamed_curve(*d, {{0, i == 3 ? 1.f : 0.f}}, false);
        }
        auto* clip = make_clip("Turn", 1, false, d);
        anim::StateMachine sm;
        sm.states.push_back(state("Turn", 0));
        auto* ctrl = make_ctrl({clip}, {}, {sm}, {anim::Layer{}});
        auto* a = make_animator("Turn", ctrl);
        auto* body = new physics3d::Rigidbody();
        body->dynamics.use_gravity = false;
        a->game_object->add_component(body);
        a->apply_root_motion = true;
        body->velocity.linear = {1, 0, 2};
        anim::update_one(a, .1f);
        expect(near(body->velocity.linear.x, 1) && near(body->velocity.linear.z, 2),
               "a rotation-only controller leaves body translation alone");
        player::destroy_immediate(a->game_object);
        delete ctrl;
        delete clip;
    }
    for (int mode : {0, 1, 2}) {
        const bool vertical = mode == 1;
        const bool planar = mode == 2;
        auto d = std::make_shared<anim::ClipData>();
        d->bindings = move_data->bindings;
        d->has_root_curve = true;
        d->root_binding = 0;
        add_streamed_curve(*d, {{0, 0}, {1, planar ? 2.f : 0.f}}, true);
        add_streamed_curve(*d, {{0, 0}, {1, vertical ? 2.f : planar ? 6e-6f : 0.f}}, true);
        add_streamed_curve(*d, {{0, 0}}, false);
        auto* clip = make_clip("Lift", 1, false, d);
        anim::StateMachine sm;
        sm.states.push_back(state("Lift", 0));
        auto* ctrl = make_ctrl({clip}, {}, {sm}, {anim::Layer{}});
        auto* a = make_animator("Lift", ctrl);
        auto* go = a->game_object;
        auto* body = new physics3d::Rigidbody();
        body->dynamics.use_gravity = false;
        go->add_component(body);
        go->transform()->set_rotation({.70710678f, 0, 0, .70710678f});
        a->apply_root_motion = true;
        anim::update_one(a, 0);
        body->velocity.linear = {1, 0, 3};
        for (int i = 0; i < 3; ++i) anim::update_one(a, .1f);
        expect(near(body->velocity.linear.z, 3), "root translation never adds vertical speed each frame");
        if (vertical)
            expect(near(go->transform()->position().z, .6f), "vertical root translation retains Transform movement");
        else if (planar)
            expect(near(go->transform()->position().x, 0) && near(body->velocity.linear.x, 2),
                   "roundoff in the vertical axis does not apply both velocity and direct motion");
        else
            expect(near(body->velocity.linear.x, 0), "stationary root translation clears lateral speed");
        player::destroy_immediate(go);
        delete ctrl;
        delete clip;
    }
#endif

    {
        auto* root = make_go("NestedMover", nullptr);
        auto* model = make_go("Model", root->transform())->transform();
        make_go("Rig", model);
        auto* avatar = new Avatar();
        avatar->data.skeleton.ids = {0, h("Rig")};
        avatar->data.motion_index = 1;
        auto* a = new Animator();
        root->add_component(a);
        a->set_avatar(avatar);
        a->controller = move_ctrl;
        a->apply_root_motion = true;
        anim::update_one(a, 0);
        anim::update_one(a, .1f);
        expect(near(anim::delta_position(a).x, .2f, 1e-3f) && near(model->local_position.x, 0),
               "nested avatar keeps root displacement on the animator");
        player::destroy_immediate(root);
        retire_object(avatar);
        flush_graveyard();
    }

    // 6. Two layers: an override layer at weight 0.5 blends its alpha over the base layer's default, the same every
    //    frame (each layer pass starts from a clean accumulation).
    GameObject* root2 = make_go("root2", nullptr);
    GameObject* body2 = make_go("body", root2->transform());
    auto* sr2 = new render::SpriteRenderer();
    body2->add_component(sr2);
    auto* layered = new RuntimeAnimatorController(ClassID::AnimatorController);
    layered->clips = {idle, run};
    {
        auto d = std::make_shared<anim::ControllerData>();
        anim::Layer base, over;
        base.state_machine = 0;
        over.state_machine = 1;
        over.default_weight = 0.5f;
        d->layers = {base, over};
        anim::StateMachine sm0, sm1;
        sm0.states.push_back(state("Idle", 0));
        sm1.states.push_back(state("Run", 1));
        d->state_machines = {sm0, sm1};
        layered->data = std::move(d);
    }
    auto* a2 = new Animator();
    root2->add_component(a2);
    a2->controller = layered;
    step(1, 0.1f);
    expect(near(sr2->color.a, 0.75f) && sr2->sprite == sprite0, "an override layer at 0.5 blends over the base layer");
    step(3, 0.1f);
    expect(near(sr2->color.a, 0.75f), "layer blending is the same on later frames");
    expect(near(anim::layer_weight(a2, 1), 0.5f) && anim::layer_count(a2) == 2, "layer count and weight");
    anim::set_layer_weight(a2, 1, 1.0f);
    step(1, 0.1f);
    expect(near(sr2->color.a, 0.5f), "SetLayerWeight(1) gives the override layer the whole say");

    // 7. A layer at weight 0 changes nothing, even where the base layer (without write defaults) animates nothing.
    {
        GameObject* r = make_go("root7", nullptr);
        GameObject* b = make_go("body", r->transform());
        auto* srz = new render::SpriteRenderer();
        b->add_component(srz);
        anim::State hold = state("Hold", 0);
        hold.write_defaults = false;
        anim::StateMachine sm0, sm1;
        sm0.states = {hold};
        sm1.states = {state("Run", 1)};
        anim::Layer base, over;
        over.state_machine = 1;
        over.default_weight = 0.0f;
        AnimationClip* plain7 = event_clip("Plain7", 1.0f, true, {});
        auto* c = make_ctrl({plain7, run}, {}, {sm0, sm1}, {base, over});
        auto* az = new Animator();
        r->add_component(az);
        az->controller = c;
        step(1, 0.1f);
        srz->color.a = 0.3f;  // a script's value
        step(2, 0.1f);
        expect(near(srz->color.a, 0.3f), "a layer at weight 0 doesn't write the default over the scene's value");
    }

    // 8. An override controller built on the playing controller keeps the state.
    {
        anim::play(a, int32_t(h("Run")), 0, 0.0f, false);
        step(2, 0.1f);  // the entry frame samples 0, the next one 0.1 s
        auto* aoc = new RuntimeAnimatorController(ClassID::AnimatorOverrideController);
        aoc->base_controller = ctrl;
        anim::set_controller(a, aoc);
        anim::StateInfo si;
        expect(a->controller == aoc && anim::state_info(a, 0, false, &si) && uint32_t(si.short_name_hash) == h("Run") &&
                   near(si.normalized_time, 0.2f),
               "swapping to an override controller on the same controller keeps the state and its time");
        anim::set_controller(a, ctrl);
        expect(current_state(a) == h("Run"), "and swapping back keeps it too");
    }

    AnimationClip* plain = event_clip("Plain", 1.0f, true, {});

    // 9. Interruption: an Any State transition interrupts a transition whose interruption source is None.
    {
        anim::StateMachine sm;
        sm.states = {state("A", 0), state("B", 0), state("C", 0)};
        sm.states[0].transitions = {go_to(1, {when("ToB")}, 1.0f)};
        anim::Transition any = go_to(2, {when("ToC")});
        any.can_transition_to_self = false;
        sm.any_state = {any};
        auto* c = make_ctrl({plain}, {param("ToB", anim::kParamBool), param("ToC", anim::kParamBool)}, {sm},
                            {anim::Layer{}});
        Animator* x = make_animator("any", c);
        step(1, 0.1f);
        anim::set_bool(x, int32_t(h("ToB")), true);
        step(1, 0.1f);
        expect(anim::is_in_transition(x, 0) && next_state(x) == h("B"), "A -> B starts (interruption source None)");
        anim::set_bool(x, int32_t(h("ToC")), true);
        step(1, 0.1f);
        expect(current_state(x) == h("C") && !anim::is_in_transition(x, 0),
               "an Any State transition interrupts it all the same");
    }

    // 10. Ordered interruption, "Current State then Next State": the search ends at the active transition, so the
    //     source's later transitions and the next state's are not considered; earlier ones are.
    for (int ordered = 1; ordered >= 0; ordered--) {
        anim::StateMachine sm;
        sm.states = {state("A", 0), state("B", 0), state("C", 0), state("D", 0), state("E", 0)};
        anim::Transition active = go_to(1, {when("ToB")}, 1.0f);
        active.interruption = anim::kInterruptSourceThenDestination;
        active.ordered_interruption = ordered != 0;
        sm.states[0].transitions = {go_to(2, {when("X")}), active, go_to(3, {when("Y")})};
        sm.states[1].transitions = {go_to(4, {when("Y")})};
        auto* c = make_ctrl({plain},
                            {param("X", anim::kParamBool), param("ToB", anim::kParamBool), param("Y", anim::kParamBool)},
                            {sm}, {anim::Layer{}});
        Animator* x = make_animator(ordered ? "ordered" : "unordered", c);
        step(1, 0.1f);
        anim::set_bool(x, int32_t(h("ToB")), true);
        step(1, 0.1f);
        anim::set_bool(x, int32_t(h("Y")), true);
        step(1, 0.1f);
        if (ordered) {
            expect(anim::is_in_transition(x, 0) && current_state(x) == h("A") && next_state(x) == h("B"),
                   "ordered: transitions after the active one (the source's and the next state's) don't interrupt");
            anim::set_bool(x, int32_t(h("X")), true);
            step(1, 0.1f);
            expect(current_state(x) == h("C"), "ordered: a transition before the active one interrupts");
        } else {
            expect(current_state(x) == h("D"), "unordered: the source's later transition interrupts first");
        }
    }

    // 11. A trigger two layers test fires in both, then is consumed.
    {
        anim::StateMachine sm;
        sm.states = {state("A", 0), state("B", 0)};
        sm.states[0].transitions = {go_to(1, {when("T")})};
        anim::Layer l0, l1;
        l1.state_machine = 1;
        auto* c = make_ctrl({plain}, {param("T", anim::kParamTrigger)}, {sm, sm}, {l0, l1});
        Animator* x = make_animator("triggers", c);
        step(1, 0.1f);
        anim::set_trigger(x, int32_t(h("T")), true);
        step(1, 0.1f);
        expect(current_state(x, 0) == h("B") && current_state(x, 1) == h("B"), "a shared trigger fires in both layers");
        expect(!anim::get_bool(x, int32_t(h("T"))), "and is consumed after both");
    }

    // 12. Entry: start-up takes Entry's conditional transitions, with the parameters set before the first update.
    {
        anim::StateMachine sm;
        sm.states = {state("A", 0), state("B", 0)};
        sm.default_state = 0;
        anim::Selector entry;
        entry.is_entry = true;
        entry.full_path_hash = h("Base Layer");
        anim::SelectorTransition to_b, to_a;
        to_b.destination = 1;
        to_b.conditions = {when("StartB")};
        to_a.destination = 0;
        entry.transitions = {to_b, to_a};
        sm.selectors = {entry};
        anim::Layer l;
        l.name_hash = h("Base Layer");
        auto* c = make_ctrl({plain}, {param("StartB", anim::kParamBool)}, {sm}, {l});
        Animator* x = make_animator("entryB", c);
        Animator* y = make_animator("entryA", c);
        expect(current_state(x) == h("A"), "before the first update the entry state follows the default parameters");
        anim::set_bool(x, int32_t(h("StartB")), true);
        step(1, 0.1f);
        expect(current_state(x) == h("B"), "Entry's conditional transition picks the start state");
        expect(current_state(y) == h("A"), "without the condition Entry's default transition does");
    }

    // 13. A non-looping state's exit time below 1 is reached at every k + e, as Unity's player does (conformance probe
    //     animator-exit-time): a condition that turns true after 0.75 fires at 1.75, not before.
    {
        AnimationClip* once = event_clip("Once", 1.0f, false, {});
        anim::StateMachine sm;
        sm.states = {state("R", 0), state("S", 0)};
        anim::Transition t = go_to(1, {when("Go")});
        t.has_exit_time = true;
        t.exit_time = 0.75f;
        sm.states[0].transitions = {t};
        auto* c = make_ctrl({once}, {param("Go", anim::kParamBool)}, {sm}, {anim::Layer{}});
        Animator* late = make_animator("exit-late", c);
        Animator* ready = make_animator("exit-ready", c);
        anim::set_bool(ready, int32_t(h("Go")), true);
        step(4, 0.25f);  // past 0.75 with Go false for `late`
        expect(current_state(ready) == h("S"), "the exit time with its condition true fires at 0.75");
        anim::set_bool(late, int32_t(h("Go")), true);
        step(2, 0.25f);  // 1.0 -> 1.5
        expect(current_state(late) == h("R"), "a non-looping state's exit time doesn't fire between crossings");
        step(1, 0.25f);  // over 1.75
        expect(current_state(late) == h("S"), "a non-looping state's exit time is retried at 1.75");
    }

    // 14. Events at the edges of a transition.
    {
        AnimationClip* src = event_clip("Src", 1.0f, true, {{0.7f, "OnLate"}});
        AnimationClip* hit = event_clip("Hit", 1.0f, false, {{0.0f, "OnHitStart"}});
        AnimationClip* mid = event_clip("Mid", 1.0f, false, {{0.5f, "OnMid"}});
        anim::StateMachine sm;
        sm.states = {state("A", 0), state("B", 1), state("C", 2), state("D", 0)};
        anim::Transition to_c = go_to(2, {when("GoC")}, 0.25f);
        to_c.offset = 0.5f;
        sm.states[0].transitions = {go_to(1, {when("GoB")}, 0.25f), to_c, go_to(3, {when("GoD")}, 0.25f)};
        auto* c = make_ctrl({src, hit, mid},
                            {param("GoB", anim::kParamBool), param("GoC", anim::kParamBool), param("GoD", anim::kParamBool)},
                            {sm}, {anim::Layer{}});
        Animator* xb = make_animator("events-b", c);
        Animator* xc = make_animator("events-c", c);
        Animator* xd = make_animator("events-d", c);
        step(3, 0.125f);  // 0.375
        anim::set_bool(xb, int32_t(h("GoB")), true);
        anim::set_bool(xc, int32_t(h("GoC")), true);
        anim::set_bool(xd, int32_t(h("GoD")), true);
        step(1, 0.125f);  // 0.5: the transitions start, their destinations at weight 0
        expect(g_event_counts["OnHitStart"] == 1, "the destination's event at time 0 fires as the transition starts");
        expect(g_event_counts["OnMid"] == 1, "the destination's event at its start offset fires");
        step(1, 0.125f);  // 0.625, progress 0.5
        expect(g_event_counts["OnLate"] == 0, "no source event before its time");
        step(1, 0.125f);  // 0.75, progress 1: the blend's last step crosses 0.7, then A is left
        expect(!anim::is_in_transition(xd, 0) && current_state(xd) == h("D"), "the transition completes");
        expect(g_event_counts["OnLate"] == 3, "source events crossed in the last blend step fire (once per Animator)");
        step(2, 0.125f);
        expect(g_event_counts["OnHitStart"] == 1 && g_event_counts["OnMid"] == 1 && g_event_counts["OnLate"] == 3,
               "and none fires twice");
    }

    // 15. Lifetime: scripts run by the Animator's own writes replace its controller (and runtime) mid-update.
    anim::register_float_property(212, "m_Probe", probe_get, probe_set);
    {
        auto probe_data = std::make_shared<anim::ClipData>();
        anim::Binding b;
        b.path = h("body");
        b.attribute = h("m_Probe");
        b.type_id = 212;
        probe_data->bindings.push_back(b);
        probe_data->constants = {5.0f};
        AnimationClip* probe = make_clip("Probe", 1.0f, true, probe_data);
        anim::StateMachine sm;
        sm.states = {state("P", 0)};
        auto* c = make_ctrl({probe}, {}, {sm}, {anim::Layer{}});
        anim::StateMachine sm2;
        sm2.states = {state("Q", 0)};
        g_other = make_ctrl({plain}, {}, {sm2}, {anim::Layer{}});

        // On disable, with writeDefaultValuesOnDisable: the default's write swaps the controller.
        GameObject* r = make_go("life", nullptr);
        GameObject* body3 = make_go("body", r->transform());
        body3->add_component(new render::SpriteRenderer());
        auto* x = new Animator();
        r->add_component(x);
        x->controller = c;
        x->write_defaults_on_disable = true;
        step(1, 0.1f);
        expect(near(g_probe, 5.0f), "the probe is animated");
        g_victim = x;
        g_mischief = 1;
        x->enabled = false;
        step(1, 0.1f);
        expect(near(g_probe, 0.0f) && x->controller == g_other && x->runtime && current_state(x) == h("Q"),
               "a controller swapped by the disable's writes keeps its new runtime");

        // During the update: the write runs a nested Update of the same Animator, then swaps its controller.
        g_probe = 0;
        GameObject* r2 = make_go("life2", nullptr);
        GameObject* body4 = make_go("body", r2->transform());
        body4->add_component(new render::SpriteRenderer());
        auto* y = new Animator();
        r2->add_component(y);
        y->controller = c;
        g_victim = y;
        g_mischief = 2;
        step(1, 0.1f);
        // The swap wrote the old controller's defaults back (the probe's 0) before the new controller took over.
        expect(near(g_probe, 0.0f) && y->controller == g_other && current_state(y) == h("Q"),
               "a nested Update is ignored and a mid-update controller swap ends the step cleanly");
        step(2, 0.1f);
        expect(current_state(y) == h("Q"), "the Animator runs on with its new controller");
    }

    // 16. Layers over a base state without write defaults that leaves the property alone: the layers compose over
    //     what the scene holds apart from the Animator, the same every frame (no feedback from their own result).
    {
        auto alpha_clip = [&](const char* name, std::vector<std::pair<float, float>> keys) {
            auto d = std::make_shared<anim::ClipData>();
            anim::Binding b;
            b.path = h("body");
            b.attribute = h("m_Color.a");
            b.type_id = 212;
            d->bindings.push_back(b);
            add_streamed_curve(*d, keys, true);
            return make_clip(name, 1.0f, true, d);
        };
        AnimationClip* half = alpha_clip("Half", {{0.0f, 0.5f}});
        AnimationClip* fade = alpha_clip("Fade", {{0.0f, 0.5f}, {1.0f, 0.0f}});  // 0.5 at its first frame, then less
        // layers: {blending, weight, clip}; base: Hold (no write defaults) or A (writes defaults) -> B (doesn't).
        auto rig = [&](const char* name, int32_t blending, float weight, uint32_t clip, bool blend_base,
                       render::SpriteRenderer** out) {
            anim::State hold = state("Hold", 0);
            hold.write_defaults = false;
            anim::StateMachine sm0, sm1;
            sm0.states = {hold};
            if (blend_base) {
                anim::State wd_on = state("A", 0), wd_off = state("B", 0);
                wd_off.write_defaults = false;
                wd_on.transitions = {go_to(1, {when("Go")}, 1.0f)};
                sm0.states = {wd_on, wd_off};
            }
            sm1.states = {state("L", clip)};
            anim::Layer base, over;
            over.state_machine = 1;
            over.default_weight = weight;
            over.blending = blending;
            auto* c = make_ctrl({plain, half, fade}, {param("Go", anim::kParamBool)}, {sm0, sm1}, {base, over});
            GameObject* r = make_go(name, nullptr);
            GameObject* b = make_go("body", r->transform());
            *out = new render::SpriteRenderer();
            b->add_component(*out);
            auto* x = new Animator();
            r->add_component(x);
            x->controller = c;
            x->ensure_initialized();
            return x;
        };
        render::SpriteRenderer *s_over, *s_add, *s_fade, *s_blend;
        rig("over", anim::kLayerOverride, 0.5f, 1, false, &s_over);
        rig("add", anim::kLayerAdditive, 1.0f, 1, false, &s_add);
        rig("add-fade", anim::kLayerAdditive, 1.0f, 2, false, &s_fade);
        Animator* xb = rig("blend-base", anim::kLayerOverride, 0.5f, 1, true, &s_blend);
        std::string seq_over, seq_add, seq_fade, seq_blend;
        bool over_ok = true, add_ok = true, fade_ok = true, blend_ok = true;
        for (int i = 1; i <= 6; i++) {
            if (i == 2) anim::set_bool(xb, int32_t(h("Go")), true);  // A -> B over 1 s from the second frame
            step(1, 0.1f);
            char buf[64];
            std::snprintf(buf, sizeof buf, " %.4f", s_over->color.a);
            seq_over += buf;
            std::snprintf(buf, sizeof buf, " %.4f", s_add->color.a);
            seq_add += buf;
            std::snprintf(buf, sizeof buf, " %.4f", s_fade->color.a);
            seq_fade += buf;
            std::snprintf(buf, sizeof buf, " %.4f", s_blend->color.a);
            seq_blend += buf;
            over_ok = over_ok && near(s_over->color.a, 0.75f);
            add_ok = add_ok && near(s_add->color.a, 1.0f);
            fade_ok = fade_ok && near(s_fade->color.a, 1.0f - 0.05f * float(i), 2e-3f);
            blend_ok = blend_ok && near(s_blend->color.a, 0.75f);
        }
        std::printf("  alpha per 0.1 s: override w0.5:%s; additive w1 (constant 0.5):%s; additive w1 (0.5 -> 0 over "
                    "1 s):%s; override w0.5 over a WD -> no-WD blend:%s\n",
                    seq_over.c_str(), seq_add.c_str(), seq_fade.c_str(), seq_blend.c_str());
        expect(over_ok, "an override layer at 0.5 over a base without write defaults holds at 0.75");
        expect(add_ok, "an additive layer of a constant clip adds nothing (its first frame is the reference)");
        expect(fade_ok, "an additive layer adds the clip's difference from its first frame, without feedback");
        expect(blend_ok, "a base blend from write defaults to none keeps the layer's result stable");
        s_add->color.a = 0.4f;  // a script's value
        step(1, 0.1f);
        expect(near(s_add->color.a, 0.4f) && near(s_over->color.a, 0.75f),
               "a value a script sets is what the layers then compose over");
    }

    // 17. An exit-time transition starts at its exit time, not at the end of the step that crossed it: with steps
    //     of 0.3 s, A (1 s, exit time 0.5, fixed 0.25 s blend) blends over 0.5 .. 0.75, so A's events at 0.7 fire
    //     and those at 0.76 and 0.8 don't.
    for (int k = 0; k < 2; k++) {
        const float dt = k == 0 ? 0.3f : 1.0f / 60.0f;
        g_event_counts.clear();
        AnimationClip* src = event_clip("Src17", 1.0f, false,
                                        {{0.7f, "OnInBlend"}, {0.76f, "OnJustAfter"}, {0.8f, "OnAfterBlend"}});
        AnimationClip* dst = event_clip("Dst17", 1.0f, true, {{0.05f, "OnDstEarly"}});
        anim::StateMachine sm;
        sm.states = {state("A", 0), state("B", 1)};
        anim::Transition t;
        t.destination = 1;
        t.has_exit_time = true;
        t.exit_time = 0.5f;
        t.duration = 0.25f;
        t.fixed_duration = true;
        sm.states[0].transitions = {t};
        Animator* x = make_animator(k == 0 ? "overshoot" : "overshoot-60", make_ctrl({src, dst}, {}, {sm}, {anim::Layer{}}));
        bool was = false;
        float began = -1, ended = -1, prog = -1, time = 0;
        for (int i = 0; i < 200 && ended < 0; i++) {
            step(1, dt);
            time += dt;
            const bool in = anim::is_in_transition(x, 0);
            if (in && !was) {
                began = time;
                anim::TransitionInfo ti;
                if (anim::transition_info(x, 0, &ti)) prog = ti.normalized_time;
            }
            if (!in && was) ended = time;
            was = in;
        }
        std::printf("  dt %.4f: blend seen from %.4f to %.4f, progress at its first step %.3f; events 0.7=%d 0.76=%d "
                    "0.8=%d dst 0.05=%d\n",
                    dt, began, ended, prog, g_event_counts["OnInBlend"], g_event_counts["OnJustAfter"],
                    g_event_counts["OnAfterBlend"], g_event_counts["OnDstEarly"]);
        expect(g_event_counts["OnInBlend"] == 1 && g_event_counts["OnJustAfter"] == 0 && g_event_counts["OnAfterBlend"] == 0,
               k == 0 ? "dt 0.3: source events fire only up to where the blend ended (0.75)"
                      : "dt 1/60: source events fire only up to where the blend ended (0.75)");
        if (k == 0) {
            expect(near(prog, 0.4f, 1e-3f), "dt 0.3: the step's 0.1 s after the exit time already counts in the blend");
            expect(g_event_counts["OnDstEarly"] == 1, "dt 0.3: the destination plays from the exit time too");
        }
        x->enabled = false;  // its events stay out of the next case's counts
    }

    // Timeline root transform offsets (AnimationOffsetPlayable), from the serialized fields as the director's parser
    // reads them (anim::TrackOffsetSource: m_TrackOffset, m_Position, m_EulerAngles; clip m_Position/m_EulerAngles).
    {
        using anim::TrackOffsetSource;
        Vector3 op{0, 0, 0};
        Quaternion oq{0, 0, 0, 1};
        // Offset modes: ApplyTransformOffsets and Auto without a controller apply; Auto with one and
        // ApplySceneOffsets don't.
        TrackOffsetSource src;
        src.track_offset = 0;
        expect(anim::timeline_root_offset(src, {0, -7.11f, -8}, {0, 0, 0}, op, oq) && near(op.y, -7.11f) && near(op.z, -8),
               "timeline offsets: ApplyTransformOffsets applies the clip's offset");
        src.track_offset = 2;
        expect(anim::timeline_root_offset(src, {1, 0, 0}, {0, 0, 0}, op, oq), "timeline offsets: Auto without a controller applies");
        src.has_controller = true;
        expect(!anim::timeline_root_offset(src, {1, 0, 0}, {0, 0, 0}, op, oq), "timeline offsets: Auto with a controller doesn't");
        src = TrackOffsetSource{};
        src.track_offset = 1;
        expect(!anim::timeline_root_offset(src, {1, 0, 0}, {0, 0, 0}, op, oq), "timeline offsets: ApplySceneOffsets isn't modelled");
        // Euler angles in Unity's order (Z, X, Y): the track's rotation turns the clip's offset, then adds its position.
        src = TrackOffsetSource{};
        src.position = {10, 0, 0};
        src.euler = {0, 0, 90};
        anim::timeline_root_offset(src, {1, 0, 0}, {0, 90, 0}, op, oq);
        const Quaternion want = anim::euler_degrees({0, 0, 90}) * anim::euler_degrees({0, 90, 0});
        expect(near(op.x, 10) && near(op.y, 1) && near(op.z, 0) && near(oq.x, want.x) && near(oq.y, want.y) &&
                   near(oq.z, want.z) && near(oq.w, want.w),
               "timeline offsets: the track's Euler rotation and position compose over the clip's");
        const Quaternion e = anim::euler_degrees({30, 40, 50});
        const Quaternion zxy =
            anim::euler_degrees({0, 40, 0}) * anim::euler_degrees({30, 0, 0}) * anim::euler_degrees({0, 0, 50});
        expect(near(e.x, zxy.x) && near(e.y, zxy.y) && near(e.z, zxy.z) && near(e.w, zxy.w), "Euler order is Z, X, Y");

        // Applied to the root's curves (path ""): a camera path keyed on position only.
        GameObject* cam = make_go("cam", nullptr);
        cam->transform()->local_rotation = anim::euler_degrees({0, 0, 30});  // rest rotation
        auto path_data = std::make_shared<anim::ClipData>();
        {
            anim::Binding b;
            b.path = 0;
            b.attribute = anim::kTransformPosition;
            b.type_id = 4;
            b.curves = 3;
            b.first_curve = 0;
            path_data->bindings.push_back(b);
            add_streamed_curve(*path_data, {{0.0f, 1.0f}, {1.0f, 1.0f}}, true);   // x
            add_streamed_curve(*path_data, {{0.0f, 7.0f}, {1.0f, 12.0f}}, true);  // y
            add_streamed_curve(*path_data, {{0.0f, 0.0f}}, false);                // z
        }
        AnimationClip* path = make_clip("Path", 1.0f, false, path_data);
        auto* ca = new Animator();
        cam->add_component(ca);
        auto* cdir = new PlayableDirector();
        using Layers = std::vector<std::vector<anim::TimelineSample>>;
        auto sample = [&](const TrackOffsetSource& s, const Vector3& clip_pos, const Vector3& clip_euler,
                          bool remove_start, float time) {
            anim::TimelineSample smp{path->instance_id, time, 1.0f};
            smp.root_offset = anim::timeline_root_offset(s, clip_pos, clip_euler, smp.offset_pos, smp.offset_rot);
            smp.remove_start = remove_start;
            return smp;
        };
        TrackOffsetSource none;
        none.track_offset = 1;
        anim::set_timeline_pose(ca, cdir->instance_id, Layers{{sample(none, {0, 0, 0}, {0, 0, 0}, false, 1.0f)}});
        step(1, 0.1f);
        Vector3 p = cam->transform()->local_position;
        expect(near(p.x, 1) && near(p.y, 12) && near(p.z, 0), "timeline: without offsets the root takes the curve's value");
        TrackOffsetSource tr;  // ApplyTransformOffsets, no track transform
        anim::set_timeline_pose(ca, cdir->instance_id, Layers{{sample(tr, {0, -7.11f, -8}, {0, 0, 0}, false, 1.0f)}});
        step(1, 0.1f);
        p = cam->transform()->local_position;
        expect(near(p.x, 1) && near(p.y, 12 - 7.11f) && near(p.z, -8), "timeline: the clip's offset moves the root");
        // removeStartOffset with a track rotated 90 degrees about z; the unkeyed rotation is the offset over the rest.
        tr.position = {0, -5, 0};
        tr.euler = {0, 0, 90};
        for (int pass = 0; pass < 2; pass++) {  // the clip's first pose is cached: the same result again
            anim::set_timeline_pose(ca, cdir->instance_id, Layers{{sample(tr, {0, 0, 0}, {0, 0, 0}, true, 1.0f)}});
            step(1, 0.1f);
        }
        p = cam->transform()->local_position;
        const Quaternion q = cam->transform()->local_rotation;
        const Quaternion want_q = anim::euler_degrees({0, 0, 120});
        // Relative to the first frame (1, 7, 0): (0, 5, 0), turned 90 degrees about z: (-5, 0, 0), then (0, -5, 0).
        expect(near(p.x, -5, 1e-3f) && near(p.y, -5, 1e-3f) && near(p.z, 0, 1e-3f),
               "timeline: removeStartOffset plays from the first frame, turned by the track's Euler rotation");
        expect(std::fabs(q.x * want_q.x + q.y * want_q.y + q.z * want_q.z + q.w * want_q.w) > 0.9999f,
               "timeline: a position-only clip turns the root's rest rotation by the offset (30 + 90 degrees)");
        path_data->loop_time = path->loop_time = true;
        path_data->prepare_loop_pose({{1, 1}, {7, 12}, {0, 0}});
        anim::set_timeline_pose(ca, cdir->instance_id, Layers{{sample(tr, {0, 0, 0}, {0, 0, 0}, true, 0.5f)}});
        anim::apply_timeline_now(ca);
        p = cam->transform()->local_position;
        expect(near(p.x, 0) && near(p.y, -5), "timeline: loop pose precedes root offsets and start removal");
        anim::release_timeline(ca, cdir->instance_id);

        // A rotation-only clip still gets the translation, from the root's rest position.
        GameObject* spinner = make_go("spinner", nullptr);
        spinner->transform()->local_position = {2, 3, 0};
        auto spin_data = std::make_shared<anim::ClipData>();
        {
            anim::Binding b;
            b.path = 0;
            b.attribute = anim::kTransformEuler;
            b.type_id = 4;
            b.curves = 3;
            b.first_curve = 0;
            spin_data->bindings.push_back(b);
            add_streamed_curve(*spin_data, {{0.0f, 30.0f}}, false);
            add_streamed_curve(*spin_data, {{0.0f, 60.0f}}, false);
            add_streamed_curve(*spin_data, {{0.0f, 90.0f}}, false);
        }
        AnimationClip* spin = make_clip("Spin", 1.0f, false, spin_data);
        auto* sa = new Animator();
        spinner->add_component(sa);
        anim::TimelineSample smp{spin->instance_id, 0.5f, 1.0f};
        TrackOffsetSource up;
        up.position = {0, 10, 0};
        smp.root_offset = anim::timeline_root_offset(up, {0, 0, 0}, {0, 0, 0}, smp.offset_pos, smp.offset_rot);
        anim::set_timeline_pose(sa, cdir->instance_id, Layers{{smp}});
        step(1, 0.1f);
        p = spinner->transform()->local_position;
        expect(near(p.x, 2) && near(p.y, 13) && near(p.z, 0), "timeline: a rotation-only clip still gets the translation");
        const Quaternion spin_q = spinner->transform()->local_rotation;
        expect(near(spin_q.x, -.183013f) && near(spin_q.y, .5f) && near(spin_q.z, .5f) &&
               near(spin_q.w, .683013f), "timeline: root offset samples XYZ Euler curves");
        anim::release_timeline(sa, cdir->instance_id);
        player::destroy_immediate(spinner);
        player::destroy_immediate(cam);
        retire_object(spin);
        retire_object(path);
        retire_object(cdir);
        flush_graveyard();
    }

    // Timeline: AnimationTrack poses (set_timeline_pose), applied in the animation update.
    {
        GameObject* troot = make_go("troot", nullptr);
        GameObject* tbody = make_go("body", troot->transform());
        auto* tsr = new render::SpriteRenderer();
        tbody->add_component(tsr);
        auto fade_data = std::make_shared<anim::ClipData>();
        {
            anim::Binding b;
            b.path = h("body");
            b.attribute = h("m_Color.a");
            b.type_id = 212;
            b.first_curve = 0;
            fade_data->bindings.push_back(b);
            add_streamed_curve(*fade_data, {{0.0f, 0.0f}, {1.0f, 1.0f}}, true);
        }
        AnimationClip* fade = make_clip("Fade", 1.0f, false, fade_data);
        auto* ta = new Animator();
        troot->add_component(ta);
        // A live director: the update releases the pose of one that is gone.
        auto* tdir = new PlayableDirector();
        const int32_t director = tdir->instance_id;
        using Layers = std::vector<std::vector<anim::TimelineSample>>;
        anim::set_timeline_pose(ta, director, Layers{{{fade->instance_id, 0.25f, 1.0f}}});
        step(1, 0.1f);
        expect(near(tsr->color.a, 0.25f), "timeline: the clip's value at its local time, with no controller");
        anim::set_timeline_pose(ta, director, Layers{{{fade->instance_id, 0.5f, 0.5f}}});
        step(1, 0.1f);
        expect(near(tsr->color.a, 0.75f), "timeline: a clip at weight 0.5 blends with the default (1)");
        anim::set_timeline_pose(ta, director, Layers{{}});
        step(1, 0.1f);
        expect(near(tsr->color.a, 1.0f), "timeline: in a gap the property goes back to its default");
        anim::set_timeline_pose(ta, director,
                                Layers{{{fade->instance_id, 0.25f, 1.0f}}, {{fade->instance_id, 0.75f, 0.5f}}});
        step(1, 0.1f);
        expect(near(tsr->color.a, 0.5f), "timeline: an override layer at weight 0.5 over the track (0.25 -> 0.75)");
        step(1, 0.1f);
        expect(near(tsr->color.a, 0.5f), "timeline: the pose stays while the director gives no new one (paused)");
        anim::release_timeline(ta, director + 1);
        expect(ta->timeline != nullptr, "timeline: another director's release leaves the pose alone");
        anim::release_timeline(ta, director);
        expect(near(tsr->color.a, 0.5f) && ta->timeline == nullptr,
               "timeline: release keeps the last pose (Unity's AnimationTracks don't revert)");

        // A track in a gap (an empty layer) leaves what the tracks before it give.
        anim::set_timeline_pose(ta, director, Layers{{{fade->instance_id, 0.25f, 1.0f}}, {}});
        step(1, 0.1f);
        expect(near(tsr->color.a, 0.25f), "timeline: a later track in a gap leaves the earlier track's value");

        // PlayableDirector.Evaluate: the pose is there at once, before any update.
        anim::set_timeline_pose(ta, director, Layers{{{fade->instance_id, 0.6f, 1.0f}}});
        anim::apply_timeline_now(ta);
        expect(near(tsr->color.a, 0.6f), "timeline: apply_timeline_now applies the pose without an update");
        anim::release_timeline(ta, director);

        // Over a controller: the timeline's value wins, and the controller doesn't run meanwhile.
        AnimationClip* tick = event_clip("Tick", 0.2f, true, {{0.1f, "OnTick"}});
        auto* tctrl = make_ctrl({run, tick}, {}, {[] {
                                    anim::StateMachine sm;
                                    sm.states = {state("Run", 0), state("Tick", 1)};
                                    return sm;
                                }()},
                                {anim::Layer{}});
        ta->controller = tctrl;
        ta->ensure_initialized();
        step(1, 0.1f);
        expect(near(tsr->color.a, 0.5f), "timeline: the controller alone drives the property (Run holds 0.5)");
        anim::play(ta, int32_t(h("Tick")), 0, 0.0f, false);
        anim::set_timeline_pose(ta, director, Layers{{{fade->instance_id, 0.1f, 1.0f}}});
        const int ticks = g_event_counts["OnTick"];
        anim::StateInfo before{};
        anim::state_info(ta, 0, false, &before);
        step(5, 0.1f);
        anim::StateInfo during{};
        anim::state_info(ta, 0, false, &during);
        expect(near(tsr->color.a, 0.1f), "timeline: its pose replaces the controller's");
        expect(g_event_counts["OnTick"] == ticks, "timeline: the controller fires no events under a director");
        expect(near(during.normalized_time, before.normalized_time), "timeline: the controller's state doesn't advance");
        anim::release_timeline(ta, director);
        step(3, 0.1f);
        expect(g_event_counts["OnTick"] > ticks, "timeline: after release the controller runs again");

        // A destroyed director lets go at the next update: the property keeps its last value.
        auto* pd = new PlayableDirector();
        const int32_t pd_id = pd->instance_id;
        ta->controller = nullptr;
        ta->ensure_initialized();
        tsr->color.a = 1.0f;
        anim::set_timeline_pose(ta, pd_id, Layers{{{fade->instance_id, 0.3f, 1.0f}}});
        step(1, 0.1f);
        expect(near(tsr->color.a, 0.3f) && ta->timeline != nullptr, "timeline: a live director's pose");
        delete pd;
        step(1, 0.1f);
        expect(near(tsr->color.a, 0.3f) && ta->timeline == nullptr, "timeline: a destroyed director lets go, the pose stays");
        delete ta;
        delete tdir;
        delete tctrl;
        delete tick;
        delete fade;
        delete tsr;
        delete tbody;
        delete troot;
    }

    // Timeline clip timing (anim::timeline_clip_at).
    {
        PlayableDirector::AnimationClipState c;
        c.start = 1.0;
        c.end = 3.0;
        c.pre_mode = 1;  // Hold
        c.post_mode = 0; // None
        c.pre_time = 1.0;
        double local = 0;
        float w = 0;
        expect(anim::timeline_clip_at(c, 2.0, false, local, w) && near(float(local), 1.0f) && near(w, 1.0f),
               "clip timing: inside the clip, local time from its start");
        expect(anim::timeline_clip_at(c, 0.5, false, local, w) && near(float(local), 0.0f),
               "clip timing: Hold before the start gives the first frame");
        expect(!anim::timeline_clip_at(c, 3.0, false, local, w), "clip timing: no post-extrapolation after the end");
        expect(anim::timeline_clip_at(c, 3.0, true, local, w) && near(float(local), 2.0f),
               "clip timing: the director held at the end still shows the clip's last frame");
        c.mix_in = 0.5;
        expect(anim::timeline_clip_at(c, 0.5, false, local, w) && near(w, 0.0f),
               "clip timing: pre-extrapolation weighs as the mix-in curve at the start (0)");
        expect(anim::timeline_clip_at(c, 1.25, false, local, w) && near(w, 0.5f),
               "clip timing: halfway through the default ease-in is 0.5");
        c.post_mode = 1;
        c.post_time = 5.0;
        c.mix_out = 0.5;
        expect(anim::timeline_clip_at(c, 4.0, false, local, w) && near(w, 0.0f) && near(float(local), 2.0f),
               "clip timing: post-extrapolation holds the end, weighed as the mix-out curve at the end (0)");
        // An authored, linear mix-in curve.
        NativeKeyframe keys[2] = {};
        keys[0].time = 0;
        keys[0].value = 0;
        keys[0].out_tangent = 1;
        keys[1].time = 1;
        keys[1].value = 1;
        keys[1].in_tangent = 1;
        intptr_t raw = create_animation_curve(keys, 2);
        c.mix_in_curve = acquire_animation_curve(raw);
        expect(c.mix_in_curve && anim::timeline_clip_at(c, 1.125, false, local, w) && near(w, 0.25f, 1e-2f),
               "clip timing: an authored mix-in curve is used (linear: 0.25 a quarter in)");
        c.mix_in_curve.reset();
        destroy_animation_curve(raw);

        PlayableDirector::AnimationClipState inf;
        inf.infinite = true;
        inf.start = 0.5;
        inf.end = 2.5;
        expect(anim::timeline_clip_at(inf, 10.0, false, local, w) && near(float(local), 9.5f) && near(w, 1.0f),
               "clip timing: an infinite clip runs at timeline time past its length");
    }

    delete a2;
    delete layered;
    delete body2;
    delete root2;
    delete ma;
    // Collider2D properties: an attack hitbox sized, moved and made a trigger by a clip (physics2d/animated.cpp). A
    // changed value bumps the collider's shape_version (the next physics sync rebuilds its fixtures); the same value
    // written again doesn't.
    {
        auto d = std::make_shared<anim::ClipData>();
        const char* attrs[] = {"m_Size.x", "m_Offset.y", "m_IsTrigger"};
        for (uint32_t i = 0; i < 3; i++) {
            anim::Binding b;
            b.path = h("hitbox");
            b.attribute = h(attrs[i]);
            b.type_id = 61;  // BoxCollider2D
            b.first_curve = i;
            d->bindings.push_back(b);
        }
        d->constants = {2.5f, 0.75f, 1.0f};
        AnimationClip* swing = make_clip("Swing", 1.0f, true, d);
        anim::StateMachine sm;
        sm.states = {state("Swing", 0)};
        auto* c = make_ctrl({swing}, {}, {sm}, {anim::Layer{}});
        GameObject* r = make_go("attacker", nullptr);
        GameObject* hb = make_go("hitbox", r->transform());
        auto* box = new physics2d::Collider2D(ClassID::BoxCollider2D);
        hb->add_component(box);
        auto* x = new Animator();
        r->add_component(x);
        x->controller = c;
        const uint32_t v0 = box->shape_version;
        step(1, 0.1f);
        expect(near(box->size.x, 2.5f) && near(box->size.y, 1.0f) && near(box->offset.y, 0.75f) && box->is_trigger,
               "a clip drives a BoxCollider2D's size, offset and isTrigger");
        expect(box->shape_version != v0, "the change marks the collider's shape for a rebuild");
        const uint32_t v1 = box->shape_version;
        step(2, 0.1f);
        expect(box->shape_version == v1, "the same values again don't rebuild it");
    }

    delete mover;
    delete move_ctrl;
    // LineRenderer and TrailRenderer properties: the width multiplier, a colour gradient key's channels and the
    // trail's emitting, as Witch's meteorite and Faye's attack clips animate them.
    {
        auto d = std::make_shared<anim::ClipData>();
        auto bind = [&](const char* path, int32_t type, const char* attribute, uint8_t custom) {
            anim::Binding b;
            b.path = h(path);
            b.attribute = h(attribute);
            b.type_id = type;
            b.custom_type = custom;
            b.first_curve = uint32_t(d->bindings.size());
            d->bindings.push_back(b);
        };
        bind("trail", 96, "m_Parameters.widthMultiplier", 30);
        bind("trail", 96, "m_Emitting", 0);
        bind("trail", 96, "m_Time", 0);
        bind("line", 120, "m_Parameters.widthMultiplier", 0);
        bind("line", 120, "m_Parameters.colorGradient.key1.g", 0);
        bind("line", 120, "m_Parameters.colorGradient.key0.a", 0);
        d->constants = {0.25f, 0.0f, 2.0f, 3.0f, 0.5f, 0.75f};
        AnimationClip* clip = make_clip("Meteorite", 1.0f, true, d);
        anim::StateMachine sm;
        sm.states = {state("M", 0)};
        auto* c = make_ctrl({clip}, {}, {sm}, {anim::Layer{}});
        GameObject* r = make_go("meteorite", nullptr);
        auto* trail = new render::TrailRenderer();
        make_go("trail", r->transform())->add_component(trail);
        auto* line = new render::LineRenderer();
        make_go("line", r->transform())->add_component(line);
        auto* x = new Animator();
        r->add_component(x);
        x->controller = c;
        x->ensure_initialized();
        step(1, 0.1f);
        expect(near(trail->width_multiplier, 0.25f) && !trail->emitting && near(trail->time, 2.0f),
               "a TrailRenderer's width multiplier, emitting and time are animated");
        expect(near(line->width_multiplier, 3.0f) && near(line->color_gradient.colors[1].g, 0.5f) &&
                   near(line->color_gradient.alphas[0], 0.75f),
               "a LineRenderer's width multiplier and colour gradient keys are animated");
    }

    // Animated material properties (Kind::Material): Animator writes via edit_property_block(),
    // which must mark has_property_block = true so property_block_if_any() exposes them at draw time.
    {
        auto* mat = new render::Material();
        const int32_t fade_id = render::property_id("_Fade");
        const int32_t color_id = render::property_id("_Color");
        mat->props.set_float(fade_id, 1.0f);
        const float init_col[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        mat->props.set_vector(color_id, init_col);

        auto d = std::make_shared<anim::ClipData>();
        // Float property: top nibble >= 8 (s.comp = -1); vector alpha channel: top nibble 3 (s.comp = 3).
        anim::Binding b_fade;
        b_fade.path = h("fx");
        b_fade.attribute = (8u << 28) | (h("_Fade") & 0x0fffffffu);
        b_fade.type_id = int32_t(ClassID::SpriteRenderer);
        b_fade.custom_type = anim::kCustomRendererMaterial;
        b_fade.first_curve = 0;
        anim::Binding b_alpha;
        b_alpha.path = h("fx");
        b_alpha.attribute = (3u << 28) | (h("_Color") & 0x0fffffffu);
        b_alpha.type_id = int32_t(ClassID::SpriteRenderer);
        b_alpha.custom_type = anim::kCustomRendererMaterial;
        b_alpha.first_curve = 1;
        d->bindings = {b_fade, b_alpha};
        d->constants = {0.35f, 0.25f};

        AnimationClip* clip = make_clip("MatFade", 1.0f, true, d);
        anim::StateMachine sm;
        sm.states = {state("Fade", 0)};
        auto* c = make_ctrl({clip}, {}, {sm}, {anim::Layer{}});
        GameObject* r = make_go("matroot", nullptr);
        auto* sr = new render::SpriteRenderer();
        sr->push_shared_material(mat);
        make_go("fx", r->transform())->add_component(sr);
        auto* x = new Animator();
        r->add_component(x);
        x->controller = c;
        x->ensure_initialized();
        expect(!sr->has_property_block && sr->property_block_if_any() == nullptr,
               "renderer starts without a MaterialPropertyBlock before animation writes");
        step(1, 0.1f);
        const render::PropertySheet* pb = sr->property_block_if_any();
        const render::PropValue* pv_fade = pb ? pb->find(fade_id) : nullptr;
        const render::PropValue* pv_color = pb ? pb->find(color_id) : nullptr;
        expect(sr->has_property_block && pb != nullptr,
               "animated material curve marks has_property_block and exposes property_block_if_any() for draw");
        expect(pv_fade && near(pv_fade->as_float(), 0.35f) && pv_color && near(pv_color->vec_component(3), 0.25f) &&
                   near(pv_color->vec_component(0), 1.0f),
               "animated float and color-channel material overrides reach the draw property block");
    }

    // ClipData::sample() fast paths: exact parity with sample_curve() across streamed, dense, and constant curves,
    // including dense boundary clamping, dense_frames == 0, and lock-free resolve_pptr().
    {
        anim::ClipData d;
        add_streamed_curve(d, {{0.0f, 1.0f}, {0.5f, 3.0f}, {1.0f, -2.0f}}, true);
        add_streamed_curve(d, {{0.0f, 10.0f}, {0.25f, 20.0f}}, false);
        d.dense_count = 3;
        d.dense_frames = 3;
        d.dense_begin = 0.2f;
        d.dense_rate = 2.0f;  // frames at t = 0.2, 0.7, 1.2
        d.dense = {
            1.0f, 2.0f, 3.0f,
            4.0f, 6.0f, 9.0f,
            10.0f, 12.0f, 15.0f,
        };
        d.constants = {7.5f, -0.25f};
        std::vector<float> buf(d.curve_count(), 0.0f);
        bool all_match = true;
        for (float t : {-1.0f, 0.0f, 0.2f, 0.45f, 0.7f, 0.95f, 1.2f, 2.0f}) {
            d.sample(t, buf.data());
            for (uint32_t i = 0; i < d.curve_count(); i++) {
                if (!near(buf[i], d.sample_curve(i, t), 1e-6f)) all_match = false;
            }
        }
        expect(all_match, "ClipData::sample matches sample_curve across streamed, dense, and constant curves");

        // dense_frames == 0 fills dense outputs with zero without reading out of bounds.
        anim::ClipData empty_dense;
        empty_dense.dense_count = 2;
        empty_dense.dense_frames = 0;
        empty_dense.constants = {42.0f};
        float out[3] = {9.0f, 9.0f, 9.0f};
        empty_dense.sample(0.5f, out);
        expect(out[0] == 0.0f && out[1] == 0.0f && out[2] == 42.0f,
               "ClipData::sample handles dense_frames == 0 alongside constants");

        // resolve_pptr lock-free fast path returns live objects and null for out-of-range/destroyed entries.
        auto* sp_live = new render::Sprite();
        auto* sp_dead = new render::Sprite();
        d.pptrs.resize(3);
        d.pptr_ids = {sp_live->instance_id, sp_dead->instance_id, 0};
        d.pptr_resolved = {1, 1, 1};
        expect(d.resolve_pptr(0) == sp_live && d.resolve_pptr(2) == nullptr && d.resolve_pptr(-1) == nullptr &&
                   d.resolve_pptr(3) == nullptr,
               "ClipData::resolve_pptr lock-free fast path returns live object and nulls");
        retire_object(sp_dead);
        expect(d.resolve_pptr(1) == nullptr, "ClipData::resolve_pptr returns null after target retirement");
        delete sp_live;
    }

    // Motion.isLooping: the clip's Loop Time.
    {
        auto is_looping = reinterpret_cast<bool (*)(intptr_t)>(
            icalls::registered_for_test("UnityEngine.Motion::get_isLooping_Injected(System.IntPtr)"));
        expect(is_looping != nullptr, "Motion.isLooping is registered");
        if (is_looping) {
            AnimationClip* looping = make_clip("Loops", 1.0f, true, std::make_shared<anim::ClipData>());
            AnimationClip* once = make_clip("Once", 1.0f, false, std::make_shared<anim::ClipData>());
            expect(is_looping(reinterpret_cast<intptr_t>(looping)) && !is_looping(reinterpret_cast<intptr_t>(once)),
                   "Motion.isLooping is the clip's Loop Time");
        }
    }

    // Pooled EvalScratch re-entrancy: an AnimationEvent firing on Animator A may step Animator B
    // via anim::update_one() without clobbering A's pending events or B's pose.
    {
        static Animator* nested_target = nullptr;
        static int nested_after = 0;
        auto* go_a = new GameObject();
        auto* tr_a = new Transform();
        go_a->add_component(tr_a);
        auto* anim_a = new Animator();
        go_a->add_component(anim_a);

        auto* go_b = new GameObject();
        auto* tr_b = new Transform();
        go_b->add_component(tr_b);
        auto* anim_b = new Animator();
        go_b->add_component(anim_b);
        nested_target = anim_b;

        auto d_a = std::make_shared<anim::ClipData>();
        add_streamed_curve(*d_a, {{0.0f, 0.0f}, {1.0f, 10.0f}}, true);
        add_streamed_curve(*d_a, {{0.0f, 0.0f}, {1.0f, 0.0f}}, true);
        add_streamed_curve(*d_a, {{0.0f, 0.0f}, {1.0f, 0.0f}}, true);
        {
            anim::Binding b;
            b.path = 0;
            b.attribute = anim::kTransformPosition;
            b.type_id = 4;
            b.first_curve = 0;
            d_a->bindings.push_back(b);
            anim::Event e1;
            e1.time = 0.2f;
            e1.function = "step_other";
            e1.message_options = 1;
            d_a->events.push_back(e1);
            anim::Event e2;
            e2.time = 0.4f;
            e2.function = "after_nested";
            e2.message_options = 1;
            d_a->events.push_back(e2);
        }
        AnimationClip* clip_a = make_clip("NestedA", 1.0f, false, d_a);

        auto d_b = std::make_shared<anim::ClipData>();
        add_streamed_curve(*d_b, {{0.0f, 0.0f}, {1.0f, 20.0f}}, true);
        add_streamed_curve(*d_b, {{0.0f, 0.0f}, {1.0f, 0.0f}}, true);
        add_streamed_curve(*d_b, {{0.0f, 0.0f}, {1.0f, 0.0f}}, true);
        {
            anim::Binding b;
            b.path = 0;
            b.attribute = anim::kTransformPosition;
            b.type_id = 4;
            b.first_curve = 0;
            d_b->bindings.push_back(b);
        }
        AnimationClip* clip_b = make_clip("NestedB", 1.0f, false, d_b);

        auto make_single_ctrl = [](AnimationClip* clip) {
            anim::StateMachine sm;
            sm.states.push_back(state("Play", 0));
            anim::Layer layer;
            layer.state_machine = 0;
            layer.default_weight = 1.0f;
            return make_ctrl({clip}, {}, {std::move(sm)}, {std::move(layer)});
        };
        RuntimeAnimatorController* ctrl_a = make_single_ctrl(clip_a);
        RuntimeAnimatorController* ctrl_b = make_single_ctrl(clip_b);
        anim_a->controller = ctrl_a;
        anim_b->controller = ctrl_b;

        nested_after = 0;
        anim::set_event_observer_for_test([](GameObject*, const anim::Event& e) {
            if (e.function == "step_other" && nested_target) anim::update_one(nested_target, 0.5f);
            if (e.function == "after_nested") nested_after++;
        });
        anim::update_one(anim_a, 0.5f);
        anim::set_event_observer_for_test(on_event);
        expect(near(tr_a->local_position.x, 5.0f) && near(tr_b->local_position.x, 10.0f) && nested_after == 1,
               "pooled EvalScratch supports re-entrant Animator evaluation from an AnimationEvent");

        nested_target = nullptr;
        delete ctrl_b;
        delete ctrl_a;
        delete clip_b;
        delete clip_a;
        delete anim_b;
        delete tr_b;
        delete go_b;
        delete anim_a;
        delete tr_a;
        delete go_a;
    }

    // Active-Animator index: tracks hierarchy activity, Behaviour.enabled, note_inactive timing,
    // mid-pass same-frame activation in creation order, and detached destruction.
    {
        const size_t base_idx = anim::active_animator_index_size();
        GameObject* parent = make_go("idx_parent", nullptr);
        parent->set_active_self(false);

        auto pos_clip = [&](const char* cname, float xval) {
            auto d = std::make_shared<anim::ClipData>();
            anim::Binding b;
            b.path = 0;
            b.attribute = 1;  // Transform.localPosition (3 floats)
            b.type_id = int32_t(ClassID::Transform);
            b.first_curve = 0;
            d->bindings = {b};
            d->constants = {xval, 0.0f, 0.0f};
            return make_clip(cname, 1.0f, true, d);
        };
        auto act_clip = [&](const char* cname, const char* target_path) {
            auto d = std::make_shared<anim::ClipData>();
            anim::Binding b;
            b.path = h(target_path);
            b.attribute = h("m_IsActive");
            b.type_id = int32_t(ClassID::GameObject);
            b.first_curve = 0;
            d->bindings = {b};
            d->constants = {1.0f};
            return make_clip(cname, 1.0f, true, d);
        };
        auto simple_ctrl = [&](AnimationClip* cl) {
            anim::StateMachine sm;
            sm.states = {state("S", 0)};
            return make_ctrl({cl}, {}, {sm}, {anim::Layer{}});
        };

        // 1. Inactive subtree stays out of the active index.
        GameObject* child = make_go("idx_child", parent->transform());
        auto* ca = new Animator();
        AnimationClip* c_clip = pos_clip("ChildX", 7.0f);
        auto* c_ctrl = simple_ctrl(c_clip);
        ca->controller = c_ctrl;
        ca->write_defaults_on_disable = true;
        child->add_component(ca);
        expect(anim::active_animator_index_size() == base_idx,
               "active index: inactive subtree Animator stays out of index");

        // 2. Activating parent inserts child; running sets default (0) -> 7.
        parent->set_active_self(true);
        expect(anim::active_animator_index_size() == base_idx + 1,
               "active index: activating parent inserts child Animator");
        step(1, 0.1f);
        expect(near(child->transform()->local_position.x, 7.0f),
               "active index: activated child Animator evaluates");

        // 3. Disabling keeps it indexed until update() runs note_inactive (writing default 0), then drops it.
        player::set_behaviour_enabled(ca, false);
        expect(anim::active_animator_index_size() == base_idx + 1,
               "active index: disabled previously-active Animator stays queued for note_inactive");
        step(1, 0.1f);
        expect(near(child->transform()->local_position.x, 0.0f) &&
                   anim::active_animator_index_size() == base_idx,
               "active index: update() runs write_defaults_on_disable and removes disabled Animator");

        // 4. Re-enabling via set_behaviour_enabled re-inserts and evaluates.
        player::set_behaviour_enabled(ca, true);
        expect(anim::active_animator_index_size() == base_idx + 1,
               "active index: re-enabling Animator re-inserts into index");
        step(1, 0.1f);
        expect(near(child->transform()->local_position.x, 7.0f),
               "active index: re-enabled Animator evaluates again");

        // A scene's serialized Animator order need not match the order a subtree becomes active.
        {
            auto* root = make_go("scene", nullptr);
            root->set_active_self(false);
            auto* first = make_go("first", root->transform());
            auto* second = make_go("second", root->transform());
            auto* first_target = make_go("target", first->transform());
            auto* second_target = make_go("target", second->transform());
            first_target->set_active_self(false);
            second_target->set_active_self(false);
            auto* second_anim = new Animator();
            auto* first_anim = new Animator();
            first_anim->from_scene_file = second_anim->from_scene_file = true;
            first_anim->controller = second_anim->controller = simple_ctrl(act_clip("On", "target"));
            second->add_component(second_anim);
            first->add_component(first_anim);
            root->set_active_self(true);
            step(1, 0.1f);
            expect(first_target->active_self() && second_target->active_self() &&
                       first_target->activation_seq < second_target->activation_seq,
                   "scene Animators activated together evaluate in subtree activation order");
            retire_object(first_anim);
            retire_object(second_anim);
            retire_object(first_target);
            retire_object(second_target);
            retire_object(first);
            retire_object(second);
            retire_object(root);
            flush_graveyard();
        }

        // 5. Mid-pass activation: earlier Animator activating a later-creation inactive GameObject
        //    evaluates the later Animator on the SAME frame (matching full-table creation order),
        //    while an earlier-creation inactive GameObject waits for the next frame.
        GameObject* mid_root = make_go("mid_root", nullptr);
        GameObject* early_go = make_go("early_go", mid_root->transform());
        early_go->set_active_self(false);
        auto* early_a = new Animator();
        AnimationClip* early_clip = pos_clip("EarlyX", 11.0f);
        auto* early_ctrl = simple_ctrl(early_clip);
        early_a->controller = early_ctrl;
        early_go->add_component(early_a);

        auto* driver_a = new Animator();
        AnimationClip* drv_late_clip = act_clip("ActivateLate", "late_go");
        auto* drv_late_ctrl = simple_ctrl(drv_late_clip);
        driver_a->controller = drv_late_ctrl;
        mid_root->add_component(driver_a);

        GameObject* late_go = make_go("late_go", mid_root->transform());
        late_go->set_active_self(false);
        auto* late_a = new Animator();
        AnimationClip* late_clip = pos_clip("LateX", 19.0f);
        auto* late_ctrl = simple_ctrl(late_clip);
        late_a->controller = late_ctrl;
        late_go->add_component(late_a);

        step(1, 0.1f);
        expect(late_go->active_in_hierarchy() && near(late_go->transform()->local_position.x, 19.0f),
               "active index: later-creation Animator activated mid-pass runs on the same frame");

        // Activate earlier-creation inactive Animator mid-pass -> must wait for the NEXT frame.
        AnimationClip* drv_early_clip = act_clip("ActivateEarly", "early_go");
        auto* drv_early_ctrl = simple_ctrl(drv_early_clip);
        anim::set_controller(driver_a, drv_early_ctrl);
        step(1, 0.1f);
        expect(early_go->active_in_hierarchy() && near(early_go->transform()->local_position.x, 0.0f),
               "active index: earlier-creation Animator activated mid-pass waits for next frame");
        step(1, 0.1f);
        expect(near(early_go->transform()->local_position.x, 11.0f),
               "active index: earlier-creation Animator evaluates on the following frame");

        // A serialized controller registers when activated, even if it was loaded before the driver.
        anim::set_controller(driver_a, drv_late_ctrl);
        early_go->set_active_self(false);
        step(1, 0.1f);
        expect(!early_go->active_in_hierarchy(), "scene controller starts inactive");
        early_a->from_scene_file = true;
        early_go->transform()->set_local_position({0, 0, 0});
        anim::set_controller(driver_a, simple_ctrl(act_clip("ActivateScene", "early_go")));
        step(1, 0.1f);
        expect(early_go->active_in_hierarchy() && near(early_go->transform()->local_position.x, 11.0f),
               "active index: scene Animator registered mid-pass uses its new activation order");

        // 6. Retiring a detached Animator that still had was_active=true cleans up its index slot.
        retire_object(parent);  // unlinks child? parent unlink only affects parent's components
        retire_object(child);   // unlinks ca while ca->runtime->was_active == true
        retire_object(ca);
        retire_object(late_a);
        retire_object(driver_a);
        retire_object(early_a);
        retire_object(late_go);
        retire_object(early_go);
        retire_object(mid_root);
        flush_graveyard();
        expect(anim::active_animator_index_size() == base_idx,
               "active index: retiring active/detached Animators leaves index count unchanged");

        // 7. Prefab-asset (persistent_asset) Animator stepped via update_one never enters the active index
        // and never gets note_inactive defaults written onto the asset during anim::update().
        {
            GameObject* prefab_go = make_go("prefab_anim_go", nullptr);
            prefab_go->persistent_asset = true;
            auto* prefab_a = new Animator();
            prefab_a->persistent_asset = true;
            prefab_a->controller = c_ctrl;
            prefab_a->write_defaults_on_disable = true;
            prefab_go->add_component(prefab_a);
            anim::update_one(prefab_a, 0.1f);
            expect(anim::active_animator_index_size() == base_idx,
                   "active index: persistent_asset Animator stepped via update_one stays out of active index");
            prefab_go->set_active_self(false);
            step(1, 0.1f);
            expect(near(prefab_go->transform()->local_position.x, 7.0f),
                   "active index: persistent_asset Animator does not get note_inactive write-defaults");
            retire_object(prefab_a);
            retire_object(prefab_go);
            flush_graveyard();
        }

        // 8. Bulk deactivation stress test: SetActive(false) on a root holding N running Animators
        // must drain note_inactive in O(N) without quadratic re-copy/re-sort per Animator.
        // A perf guard, made robust to a loaded or slow machine (parallel ctest, a 2-vCPU VM, where a single wall-
        // clock sample against a fixed 10 ms failed): the drain is measured in the thread's own CPU time, the fastest
        // of kBulkTrials deactivations, and the check is how it grows from N=500 to N=2000, not an absolute bound.
        // Linear grows ~4x (3.3-4.6x on PC); the quadratic regression (a re-snapshot per evicted Animator) grows
        // ~20x (19-22x measured with it put back). Wall time is printed for reference and only bounded far above
        // any machine's linear drain.
        constexpr int kBulkTrials = 7;
        double bulk_best_ms[3] = {};
        uint64_t bulk_best_cpu[3] = {};
        int bulk_slot = 0;
        for (int bulk_n : {500, 1000, 2000}) {
            GameObject* bulk_root = make_go("bulk_root", nullptr);
            std::vector<GameObject*> bulk_gos;
            std::vector<Animator*> bulk_anims;
            bulk_gos.reserve(size_t(bulk_n));
            bulk_anims.reserve(size_t(bulk_n));
            for (int i = 0; i < bulk_n; ++i) {
                GameObject* g = make_go("bulk_child", bulk_root->transform());
                auto* ba = new Animator();
                ba->controller = c_ctrl;
                ba->write_defaults_on_disable = true;
                g->add_component(ba);
                bulk_gos.push_back(g);
                bulk_anims.push_back(ba);
            }
            double best_ms = 1e9;
            uint64_t best_cpu = UINT64_MAX;
            bool all_indexed = true, all_evicted = true, all_restored = true;
            for (int trial = 0; trial < kBulkTrials; ++trial) {
                if (trial > 0) bulk_root->set_active_self(true);
                step(1, 0.1f);  // mark all N running (was_active = true)
                all_indexed = all_indexed && anim::active_animator_index_size() == base_idx + size_t(bulk_n);

                bulk_root->set_active_self(false);
                const auto t0 = std::chrono::steady_clock::now();
                const uint64_t c0 = thread_cpu_ticks();
                step(1, 0.1f);
                const uint64_t c1 = thread_cpu_ticks();
                const auto t1 = std::chrono::steady_clock::now();
                best_ms = std::min(best_ms, std::chrono::duration<double, std::milli>(t1 - t0).count());
                best_cpu = std::min(best_cpu, c1 - c0);
                all_evicted = all_evicted && anim::active_animator_index_size() == base_idx;
                all_restored = all_restored && near(bulk_gos.front()->transform()->local_position.x, 0.0f) &&
                               near(bulk_gos.back()->transform()->local_position.x, 0.0f);
            }
            std::printf("bulk deactivation stress (N=%d): %.3f ms wall, %llu CPU ticks (fastest of %d)\n", bulk_n,
                        best_ms, (unsigned long long)best_cpu, kBulkTrials);
            bulk_best_ms[bulk_slot] = best_ms;
            bulk_best_cpu[bulk_slot++] = best_cpu;
            expect(all_indexed, "bulk deactivation: all running Animators indexed");
            expect(all_evicted, "bulk deactivation: all Animators evicted after single note_inactive pass");
            expect(all_restored, "bulk deactivation: write_defaults_on_disable restored defaults across bulk subtree");

            for (Animator* ba : bulk_anims) retire_object(ba);
            for (GameObject* g : bulk_gos) retire_object(g);
            retire_object(bulk_root);
            flush_graveyard();
            expect(anim::active_animator_index_size() == base_idx,
                   "bulk deactivation: cleanup leaves active index unchanged");
        }
        {
            // Without a thread CPU clock, the fastest wall times; below 0.05 ms at N=500 that ratio is timer noise.
            const bool have_cpu = bulk_best_cpu[0] > 0 && bulk_best_cpu[2] > 0;
            const double growth = have_cpu ? double(bulk_best_cpu[2]) / double(bulk_best_cpu[0])
                                           : bulk_best_ms[2] / std::max(bulk_best_ms[0], 0.05);
            char what[220];
            std::snprintf(what, sizeof(what),
                          "bulk deactivation: drain stays O(N) (N=500 -> 2000: %.1fx in %s, under 10x; %.3f ms wall at "
                          "N=2000, under 100 ms)",
                          growth, have_cpu ? "thread CPU time" : "wall time", bulk_best_ms[2]);
            expect(growth < 10.0 && bulk_best_ms[2] < 100.0, what);
        }

        delete drv_early_ctrl;
        delete drv_early_clip;
        delete late_ctrl;
        delete late_clip;
        delete drv_late_ctrl;
        delete drv_late_clip;
        delete early_ctrl;
        delete early_clip;
        delete c_ctrl;
        delete c_clip;
    }

    // 18. Non-looping exitTime 1.0 with conditions and negative-speed reverse playback (e.g. a Default -> Enable
    //     -> Disable -> Enable toggle whose Disable state plays the same clip at speed -1 with cycleOffset 1 and both
    //     Enable <-> Disable transitions require hasExitTime = true, exitTime = 1.0).
    {
        auto fade_data = std::make_shared<anim::ClipData>();
        {
            anim::Binding b;
            b.path = h("body");
            b.attribute = h("m_Color.a");
            b.type_id = 212;
            fade_data->bindings.push_back(b);
            add_streamed_curve(*fade_data, {{0.0f, 0.0f}, {0.2f, 1.0f}}, true);
        }
        AnimationClip* fade = make_clip("FadeIn", 0.2f, false, fade_data);

        anim::State s_def = state("Default", 0);
        s_def.speed = 0.0f;
        s_def.transitions = {go_to(2, {when("Enable")})};

        anim::State s_dis = state("Disable", 0);
        s_dis.speed = -1.0f;
        s_dis.cycle_offset = 1.0f;
        anim::Transition dis_to_en = go_to(2, {when("Enable")});
        dis_to_en.has_exit_time = true;
        dis_to_en.exit_time = 1.0f;
        s_dis.transitions = {dis_to_en};

        anim::State s_en = state("Enable", 0);
        s_en.speed = 1.0f;
        anim::Transition en_to_dis = go_to(1, {{anim::kIfNot, h("Enable"), 0, 0}});
        en_to_dis.has_exit_time = true;
        en_to_dis.exit_time = 1.0f;
        s_en.transitions = {en_to_dis};

        anim::State s_off = state("FromOffset", 0);
        s_off.speed = 0.0f;
        anim::Transition off_to_dis = go_to(1, {when("JumpOffset")});
        off_to_dis.offset = 0.25f;
        s_off.transitions = {off_to_dis};

        anim::StateMachine sm;
        sm.states = {s_def, s_dis, s_en, s_off};
        RuntimeAnimatorController* toggle_ctrl =
            make_ctrl({fade}, {param("Enable", anim::kParamBool), param("JumpOffset", anim::kParamBool)}, {sm},
                      {anim::Layer{}});

        GameObject* tr = make_go("toggle-root", nullptr);
        GameObject* tb = make_go("body", tr->transform());
        auto* tsr = new render::SpriteRenderer();
        tb->add_component(tsr);
        auto* ta = new Animator();
        ta->controller = toggle_ctrl;
        ta->keep_state_on_disable = true;
        tr->add_component(ta);
        ta->ensure_initialized();

        // Default holds alpha at 0.
        step(1, 0.05f);
        expect(current_state(ta) == h("Default") && near(tsr->color.a, 0.0f),
               "toggle: Default state holds alpha at 0");

        // Enable = true -> enters Enable; flipping Enable = false mid-clip waits until exitTime 1.0.
        anim::set_bool(ta, int32_t(h("Enable")), true);
        step(1, 0.05f);  // transition Default -> Enable (offset 0)
        expect(current_state(ta) == h("Enable"), "toggle: Enable=true transitions Default -> Enable");
        step(2, 0.05f);  // nt = 0.5
        expect(near(tsr->color.a, 0.5f), "toggle: Enable fades alpha to 0.5 at mid-clip");
        anim::set_bool(ta, int32_t(h("Enable")), false);
        step(1, 0.05f);  // nt = 0.75 < 1.0: must not leave yet
        expect(current_state(ta) == h("Enable"), "toggle: exitTime 1.0 holds Enable until clip completes");
        anim::set_bool(ta, int32_t(h("Enable")), true);
        step(3, 0.05f);  // nt = 1.50 > 1.0 with Enable still true
        expect(current_state(ta) == h("Enable") && near(tsr->color.a, 1.0f),
               "toggle: Enable stays at alpha 1.0 past normalizedTime 1.0 while Enable is true");

        // Sleep and wake with keepStateOnDisable, then set Enable = false long after nt > 1.0.
        ta->enabled = false;
        anim::behaviour_enabled_changed(ta);
        step(2, 0.05f);
        ta->enabled = true;
        anim::behaviour_enabled_changed(ta);
        anim::set_bool(ta, int32_t(h("Enable")), false);
        step(1, 0.05f);  // nt 1.5 -> 1.75: an exit time of 1 is next reached at 2.0
        expect(current_state(ta) == h("Enable"),
               "toggle: Enable -> Disable with exitTime 1.0 waits for the next whole normalizedTime");
        step(1, 0.05f);  // crosses 2.0
        expect(current_state(ta) == h("Disable"),
               "toggle: Enable -> Disable with exitTime 1.0 fires at normalizedTime 2.0 after the condition flips");
        step(2, 0.05f);  // Disable plays backwards from cycleOffset 1.0 -> clip_nt = 0.5
        expect(near(tsr->color.a, 0.5f), "toggle: negative-speed Disable fades alpha backwards to 0.5");
        step(3, 0.05f);  // nt = 1.25 >= 1.0, clip_nt = -0.25 -> clamped to 0.0
        anim::StateInfo dinfo;
        expect(anim::state_info(ta, 0, false, &dinfo) && dinfo.normalized_time >= 1.0f && near(tsr->color.a, 0.0f),
               "toggle: negative-speed Disable reports normalizedTime >= 1.0 and clamps alpha to 0.0");

        // Enable flips back to true after Disable finished -> Disable -> Enable fires via exitTime 1.0.
        anim::set_bool(ta, int32_t(h("Enable")), true);
        step(2, 0.05f);  // nt 1.25 -> 1.75: not yet
        expect(current_state(ta) == h("Disable"), "toggle: Disable -> Enable waits for normalizedTime 2.0");
        step(1, 0.05f);  // crosses 2.0
        expect(current_state(ta) == h("Enable"),
               "toggle: Disable -> Enable with exitTime 1.0 fires at the next whole normalizedTime");
        step(4, 0.05f);
        expect(near(tsr->color.a, 1.0f), "toggle: re-entering Enable fades alpha back to 1.0");

        // Reverse entry offsets (cycleOffset 1, speed -1): entering at normalized offset 0.25 via controller transition,
        // Play and CrossFade all map to clip 1.0 - 0.25 = 0.75 (not clamped 1.25 -> 1.0).
        anim::play(ta, int32_t(h("FromOffset")), 0, 0.0f, false);
        step(1, 0.0f);
        anim::set_bool(ta, int32_t(h("JumpOffset")), true);
        step(1, 0.0f);
        expect(current_state(ta) == h("Disable") && near(tsr->color.a, 0.75f),
               "reverse offset: controller transition with offset 0.25 samples clip 0.75");
        step(1, 0.05f);  // 0.25 -> 0.50 in state, 0.75 -> 0.50 in clip
        expect(near(tsr->color.a, 0.5f), "reverse offset: stepping after transition offset advances backwards to 0.5");

        anim::play(ta, int32_t(h("Disable")), 0, 0.25f, false);
        step(1, 0.0f);
        expect(near(tsr->color.a, 0.75f), "reverse offset: Play(Disable, 0, 0.25) samples clip 0.75");
        step(1, 0.05f);
        expect(near(tsr->color.a, 0.5f), "reverse offset: stepping after Play(0.25) advances backwards to 0.5");

        // CrossFade (normalized offset 0.25) and CrossFadeInFixedTime (fixed offset 0.05 s = 0.25 of 0.2 s clip).
        anim::set_bool(ta, int32_t(h("Enable")), false);
        anim::play(ta, int32_t(h("Default")), 0, 0.0f, false);  // alpha = 0.0
        step(1, 0.0f);
        anim::cross_fade(ta, int32_t(h("Disable")), 1.0f, 0, 0.25f, 0.5f, false);
        step(1, 0.0f);  // 50/50 blend between Default (0.0) and Disable at normalized offset 0.25 (clip 0.75) -> 0.375
        expect(anim::is_in_transition(ta, 0) && near(tsr->color.a, 0.375f),
               "reverse offset: CrossFade(Disable, normalized offset 0.25) samples clip 0.75");

        anim::play(ta, int32_t(h("Default")), 0, 0.0f, false);  // alpha = 0.0
        step(1, 0.0f);
        anim::cross_fade(ta, int32_t(h("Disable")), 0.2f, 0, 0.05f, 0.5f, true);
        step(1, 0.0f);  // 50/50 blend between Default (0.0) and Disable at fixed offset 0.05 s (clip 0.75) -> 0.375
        expect(anim::is_in_transition(ta, 0) && near(tsr->color.a, 0.375f),
               "reverse offset: CrossFadeInFixedTime(Disable, 0.05 s) samples clip 0.75");
        step(2, 0.05f);  // blend completes (0.1 s remaining); Disable advanced 0.25 -> 0.75 (clip 0.25)
        expect(!anim::is_in_transition(ta, 0) && current_state(ta) == h("Disable") && near(tsr->color.a, 0.25f),
               "reverse offset: CrossFadeInFixedTime(Disable, 0.05 s) completes at clip 0.25");

        retire_object(ta);
        retire_object(tsr);
        retire_object(tb);
        retire_object(tr);
        flush_graveyard();
        delete toggle_ctrl;
        delete fade;
    }

    // 19. Any State -> B with exitTime 1, a held bool, a nonzero blend and canTransitionToSelf: the already-active
    //     Any State transition must not restart itself every frame once past the exit time. An exit time of 1 is
    //     reached at every whole normalized time (2.0 for the late bool).
    for (int sub = 0; sub < 2; sub++) {
        AnimationClip* ca = event_clip("AnyA", 1.0f, false, {});
        AnimationClip* cb = event_clip("AnyB", 1.0f, false, {});
        anim::StateMachine sm;
        sm.states = {state("A", 0), state("B", 1)};
        anim::Transition any = go_to(1, {when("Go")}, 0.4f);
        any.has_exit_time = true;
        any.exit_time = 1.0f;
        any.fixed_duration = true;
        any.can_transition_to_self = true;
        sm.any_state = {any};
        RuntimeAnimatorController* ctrl19 = make_ctrl({ca, cb}, {param("Go", anim::kParamBool)}, {sm}, {anim::Layer{}});
        Animator* x = make_animator(sub == 0 ? "any-late" : "any-cross", ctrl19);
        if (sub == 0) {
            step(6, 0.2f);  // A at nt = 1.2 with Go false
            anim::set_bool(x, int32_t(h("Go")), true);
            step(1, 0.7f);  // 1.9: no crossing yet
            expect(!anim::is_in_transition(x, 0), "any-state exitTime 1 (late bool): nothing before the next crossing");
            step(1, 0.2f);  // crosses 2.0 -> 2.1
        } else {
            anim::set_bool(x, int32_t(h("Go")), true);
            step(4, 0.2f);  // A at 0.8
            step(1, 0.3f);  // crosses 1.0 -> 1.1, rest = 1/3 -> elapsed 0.1 / 0.4 = 0.25
        }
        expect(anim::is_in_transition(x, 0) && next_state(x) == h("B"),
               sub == 0 ? "any-state exitTime >= 1 (late bool): blend starts"
                        : "any-state exitTime >= 1 (crossing): blend starts");
        anim::TransitionInfo ti0{}, ti1{};
        anim::transition_info(x, 0, &ti0);
        step(1, 0.1f);  // must advance, not reset to 0
        anim::transition_info(x, 0, &ti1);
        expect(anim::is_in_transition(x, 0) && ti1.normalized_time > ti0.normalized_time + 0.1f,
               sub == 0 ? "any-state exitTime >= 1 (late bool): blend advances without restarting"
                        : "any-state exitTime >= 1 (crossing): blend advances without restarting");
        step(4, 0.1f);  // blend finishes
        expect(!anim::is_in_transition(x, 0) && current_state(x) == h("B"),
               sub == 0 ? "any-state exitTime >= 1 (late bool): blend completes with bool held true"
                        : "any-state exitTime >= 1 (crossing): blend completes with bool held true");
        x->enabled = false;
        anim::behaviour_enabled_changed(x);
    }

    // 20. A condition that turns true after the exit time (conformance probe animator-exit-time): an exit time of 1 is
    //     reached again at every whole normalized time, an exit time above 1 only once; looping or not alike.
    for (int loop_clip = 0; loop_clip < 2; loop_clip++) {
        for (float exit_t : {1.0f, 2.5f}) {
            AnimationClip* clip20 = event_clip("Clip20", 1.0f, loop_clip != 0, {});
            anim::StateMachine sm;
            sm.states = {state("Src", 0), state("Dst", 0)};
            anim::Transition t = go_to(1, {when("Go")});
            t.has_exit_time = true;
            t.exit_time = exit_t;
            sm.states[0].transitions = {t};
            RuntimeAnimatorController* ctrl20 =
                make_ctrl({clip20}, {param("Go", anim::kParamBool)}, {sm}, {anim::Layer{}});
            Animator* late = make_animator("ex20-late", ctrl20);
            Animator* on_time = make_animator("ex20-ontime", ctrl20);
            anim::set_bool(on_time, int32_t(h("Go")), true);
            // Step past exit_t (to 1.2 for e=1.0, 2.8 for e=2.5).
            const int pre_steps = exit_t > 2.0f ? 14 : 6;
            step(pre_steps, 0.2f);
            expect(current_state(on_time) == h("Dst"),
                   loop_clip ? (exit_t > 2.0f ? "looping e=2.5: fires when condition holds at crossing"
                                              : "looping e=1.0: fires when condition holds at crossing")
                             : (exit_t > 2.0f ? "non-looping e=2.5: fires when condition holds at crossing"
                                              : "non-looping e=1.0: fires when condition holds at crossing"));
            expect(current_state(late) == h("Src"), "late animator stays in Src while condition is false");
            anim::set_bool(late, int32_t(h("Go")), true);
            step(6, 0.2f);  // +1.2: over the next whole normalized time
            if (exit_t > 2.0f) {
                expect(current_state(late) == h("Src"),
                       loop_clip ? "looping e=2.5: late condition after the crossing does not fire"
                                 : "non-looping e=2.5: late condition after the crossing does not fire");
            } else {
                expect(current_state(late) == h("Dst"),
                       loop_clip ? "looping e=1.0: late condition fires at the next whole normalized time"
                                 : "non-looping e=1.0: late condition fires at the next whole normalized time");
            }
            late->enabled = false;
            on_time->enabled = false;
            anim::behaviour_enabled_changed(late);
            anim::behaviour_enabled_changed(on_time);
        }
    }

    // 21. Negative speedMultiplier: state time advances by |authoredSpeed| * multiplier (signed by multiplier), clip
    //     samples signed, exit crossings and within-frame start points follow motion direction, and blends progress.
    {
        auto ramp_data = std::make_shared<anim::ClipData>();
        {
            anim::Binding b;
            b.path = h("body");
            b.attribute = h("m_Color.a");
            b.type_id = 212;
            ramp_data->bindings.push_back(b);
            add_streamed_curve(*ramp_data, {{0.0f, 0.0f}, {1.0f, 1.0f}}, true);
        }
        AnimationClip* ramp = make_clip("Ramp21", 1.0f, false, ramp_data);
        anim::State s_fwd = state("Fwd", 0);
        s_fwd.speed = 1.0f;
        s_fwd.speed_param = h("Mult");
        anim::Transition to_done_75 = go_to(1, {});
        to_done_75.has_exit_time = true;
        to_done_75.exit_time = 0.75f;
        anim::Transition to_done_50 = go_to(1, {when("BackExit")}, 0.4f);
        to_done_50.has_exit_time = true;
        to_done_50.exit_time = 0.5f;
        to_done_50.fixed_duration = false;
        s_fwd.transitions = {to_done_75, to_done_50};

        anim::StateMachine sm;
        sm.states = {s_fwd, state("Done", 0)};
        anim::Parameter mult_p = param("Mult", anim::kParamFloat);
        mult_p.default_float = 1.0f;
        RuntimeAnimatorController* ctrl21 =
            make_ctrl({ramp}, {mult_p, param("BackExit", anim::kParamBool)}, {sm}, {anim::Layer{}});

        GameObject* r21 = make_go("mult-root", nullptr);
        GameObject* b21 = make_go("body", r21->transform());
        auto* sr21 = new render::SpriteRenderer();
        b21->add_component(sr21);
        auto* a21 = new Animator();
        a21->controller = ctrl21;
        r21->add_component(a21);
        a21->ensure_initialized();

        step(3, 0.2f);  // nt = 0.6
        anim::StateInfo si21{};
        expect(anim::state_info(a21, 0, false, &si21) && near(si21.normalized_time, 0.6f) && near(sr21->color.a, 0.6f),
               "speedMultiplier +1: advances state and pose to 0.6");
        // Flip multiplier to -1 and step 0.2 -> state and pose move to 0.4; exit at 0.75 must NOT fire.
        anim::set_float(a21, int32_t(h("Mult")), -1.0f);
        step(1, 0.2f);
        expect(current_state(a21) == h("Fwd") && !anim::is_in_transition(a21, 0),
               "speedMultiplier -1: moving 0.6 -> 0.4 does not fire exit at 0.75");
        expect(anim::state_info(a21, 0, false, &si21) && near(si21.normalized_time, 0.4f) && near(sr21->color.a, 0.4f),
               "speedMultiplier -1: both state normalizedTime and pose move to 0.4");

        // Backward exit crossing with within-frame start point and normalized-duration blend progression.
        anim::set_float(a21, int32_t(h("Mult")), 1.0f);
        step(1, 0.2f);  // back up to 0.6
        anim::set_bool(a21, int32_t(h("BackExit")), true);
        anim::set_float(a21, int32_t(h("Mult")), -1.0f);
        step(1, 0.2f);  // 0.6 -> 0.4 crosses 0.5 halfway (rest = 0.5, |span|*rest/0.4 = 0.25)
        anim::TransitionInfo ti21{};
        expect(anim::is_in_transition(a21, 0) && anim::transition_info(a21, 0, &ti21) && near(ti21.normalized_time, 0.25f),
               "speedMultiplier -1: backward crossing at 0.5 starts normalized blend at 0.25 within the frame");
        step(1, 0.2f);  // progress -> 0.75
        expect(anim::is_in_transition(a21, 0) && anim::transition_info(a21, 0, &ti21) && near(ti21.normalized_time, 0.75f),
               "speedMultiplier -1: active normalized-duration blend keeps progressing while moving backwards");
        step(1, 0.2f);  // progress >= 1.0 -> completes to Done
        expect(!anim::is_in_transition(a21, 0) && current_state(a21) == h("Done"),
               "speedMultiplier -1: active blend completes to destination");

        retire_object(a21);
        retire_object(sr21);
        retire_object(b21);
        retire_object(r21);
        flush_graveyard();
        delete ctrl21;
        delete ramp;
    }

    // 22. Reverse AnimationEvents: fire in playback order, deduplicate step boundaries and clamped ends, and wrap
    //     across looping boundaries.
    {
        auto join = [](const std::vector<std::string>& v) {
            std::string s;
            for (size_t i = 0; i < v.size(); i++) {
                if (i) s += ',';
                s += v[i];
            }
            return s;
        };
        AnimationClip* rev_once =
            event_clip("RevOnce", 1.0f, false,
                       {{0.0f, "E00"}, {0.25f, "E25"}, {0.3f, "E30"}, {0.5f, "E50"}, {0.7f, "E70"}, {0.75f, "E75"}});
        AnimationClip* rev_loop = event_clip("RevLoop", 1.0f, true,
                                             {{0.0f, "L00"}, {0.125f, "L125"}, {0.75f, "L75"}, {0.875f, "L875"}});
        anim::State s_once = state("Once", 0);
        s_once.speed = 1.0f;
        s_once.speed_param = h("Mult");
        anim::State s_loop = state("Loop", 1);
        s_loop.speed = 1.0f;
        s_loop.speed_param = h("Mult");
        anim::StateMachine sm;
        sm.states = {s_once, s_loop};
        anim::Parameter mult_p = param("Mult", anim::kParamFloat);
        mult_p.default_float = 1.0f;
        RuntimeAnimatorController* ctrl22 = make_ctrl({rev_once, rev_loop}, {mult_p}, {sm}, {anim::Layer{}});
        Animator* a22 = make_animator("rev-events", ctrl22);
        g_log_target = a22->game_object;

        // Single reverse step 0.8 -> 0.2 fires interior events (0.75, 0.7, 0.5, 0.3, 0.25) in descending playback order.
        step(1, 0.8f);  // forward 0.0 -> 0.8
        g_event_log.clear();
        anim::set_float(a22, int32_t(h("Mult")), -1.0f);
        step(1, 0.6f);  // reverse 0.8 -> 0.2
        const std::string single = join(g_event_log);
        expect(single == "E75,E70,E50,E30,E25",
               "reverse events: 0.8 -> 0.2 fires events in descending playback order");

        // Endpoint dedup across consecutive reverse steps on exact binary boundaries (0.75 -> 0.5 -> 0.25 -> -0.25 -> -0.5).
        anim::play(a22, int32_t(h("Once")), 0, 0.75f, false);
        step(1, 0.0f);  // consume fresh at 0.75 (fires E75 once)
        g_event_log.clear();
        step(1, 0.25f);  // 0.75 -> 0.5 (E75 must not double-fire; E70, E50 fire)
        const std::string s1 = join(g_event_log);
        g_event_log.clear();
        step(1, 0.25f);  // 0.5 -> 0.25 (E50 must not double-fire; E30, E25 fire)
        const std::string s2 = join(g_event_log);
        g_event_log.clear();
        step(1, 0.5f);  // 0.25 -> -0.25 (E25 must not double-fire; E00 fires)
        const std::string s3 = join(g_event_log);
        g_event_log.clear();
        step(1, 0.25f);  // -0.25 -> -0.5 (clamped at 0: E00 must not double-fire)
        const std::string s4 = join(g_event_log);
        expect(s1 == "E70,E50" && s2 == "E30,E25" && s3 == "E00" && s4.empty(),
               "reverse events: consecutive steps deduplicate boundaries (0.75, 0.5, 0.25) and clamped 0.0");

        // Looping reverse wrap across 0.0 and exact wrap-boundary dedup at -1.0.
        anim::play(a22, int32_t(h("Loop")), 0, 0.25f, false);
        step(1, 0.0f);  // consume fresh at 0.25
        g_event_log.clear();
        step(1, 0.5f);  // 0.25 -> -0.25 across loop wrap 0.0 (crosses 0.125, 0.0, -0.125=0.875, -0.25=0.75)
        const std::string l1 = join(g_event_log);
        g_event_log.clear();
        step(1, 0.75f);  // -0.25 -> -1.0 (L75 at -0.25 must not double-fire; crosses -0.875=0.125 and -1.0=0.0)
        const std::string l2 = join(g_event_log);
        g_event_log.clear();
        step(1, 0.25f);  // -1.0 -> -1.25 (L00 at -1.0 must not double-fire; crosses -1.125=0.875 and -1.25=0.75)
        const std::string l3 = join(g_event_log);
        expect(l1 == "L125,L00,L875,L75" && l2 == "L125,L00" && l3 == "L875,L75",
               "reverse events: looping wrap fires in playback order and deduplicates wrap boundaries");

        g_log_target = nullptr;
        a22->enabled = false;
        anim::behaviour_enabled_changed(a22);
    }

    // 23. Compiled controller binding fast path: incremental CRC32 (including empty names & first-wins siblings),
    //     Euler + Quaternion slot sharing across clips, pooled SetActive(false)/SetActive(true) rebind capturing
    //     mutated defaults, mid-flight AnimatorOverrideController introducing a new path, and lazy culling.
    {
        // 23a. Incremental crc32_update parity across normal, empty-prefix, and empty-segment paths.
        auto inc_path = [](const std::vector<const char*>& parts) {
            uint32_t crc = 0xffffffffu;
            bool nonempty = false;
            for (const char* p : parts) {
                const size_t n = std::strlen(p);
                if (nonempty) crc = anim::crc32_update(crc, "/", 1);
                if (n > 0) crc = anim::crc32_update(crc, p, n);
                nonempty = nonempty || n > 0;
            }
            return crc ^ 0xffffffffu;
        };
        expect(inc_path({"A", "B", "C"}) == h("A/B/C") && inc_path({"", "leaf"}) == h("leaf") &&
                   inc_path({"A", "", "B"}) == h("A//B") && inc_path({"A", ""}) == h("A/") && inc_path({""}) == h(""),
               "fast-bind: incremental crc32_update matches crc32 including empty segments");

        // 23b. Scene with empty intermediate child, duplicate same-named siblings, Euler+Quat clips, and extra override target.
        GameObject* root23 = make_go("root23", nullptr);
        GameObject* empty_mid = make_go("", root23->transform());
        GameObject* empty_leaf = make_go("empty_leaf", empty_mid->transform());  // path "" + "empty_leaf" = "empty_leaf"
        GameObject* dup_a = make_go("dup", root23->transform());
        GameObject* dup_b = make_go("dup", root23->transform());
        GameObject* mid_a = make_go("A", root23->transform());
        GameObject* mid_empty = make_go("", mid_a->transform());
        GameObject* deep_b = make_go("B", mid_empty->transform());  // path "A//B"
        GameObject* extra = make_go("override_only", root23->transform());
        auto* extra_sr = new render::SpriteRenderer();
        extra->add_component(extra_sr);

        // Clip 0: Euler rotation on "dup", position x on "empty_leaf", position x on "A//B".
        auto d0 = std::make_shared<anim::ClipData>();
        {
            anim::Binding b_rot;
            b_rot.path = h("dup");
            b_rot.attribute = anim::kTransformEuler;
            b_rot.type_id = 4;
            b_rot.custom_type = 14;  // Unity's serialized customType for localEulerAnglesRaw
            b_rot.curves = 3;
            b_rot.first_curve = 0;
            anim::Binding b_el;
            b_el.path = h("empty_leaf");
            b_el.attribute = anim::kTransformPosition;
            b_el.type_id = 4;
            b_el.curves = 3;
            b_el.first_curve = 3;
            anim::Binding b_ab;
            b_ab.path = h("A//B");
            b_ab.attribute = anim::kTransformPosition;
            b_ab.type_id = 4;
            b_ab.curves = 3;
            b_ab.first_curve = 6;
            d0->bindings = {b_rot, b_el, b_ab};
            d0->constants = {0.0f, 0.0f, 90.0f, 5.0f, 0.0f, 0.0f, 7.0f, 0.0f, 0.0f};
        }
        AnimationClip* clip0 = make_clip("EulerClip", 1.0f, true, d0);

        // Clip 1: Quaternion rotation on "dup" (must collapse into the same Rotation slot as clip0's Euler).
        auto d1 = std::make_shared<anim::ClipData>();
        {
            const Quaternion q180 = anim::euler_degrees({0, 0, 180});
            anim::Binding b_quat;
            b_quat.path = h("dup");
            b_quat.attribute = anim::kTransformRotation;
            b_quat.type_id = 4;
            b_quat.curves = 4;
            b_quat.first_curve = 0;
            d1->bindings = {b_quat};
            d1->constants = {q180.x, q180.y, q180.z, q180.w};
        }
        AnimationClip* clip1 = make_clip("QuatClip", 1.0f, true, d1);

        // Override clip: animates "override_only" alpha (not present in base controller's unique_paths!).
        auto dov = std::make_shared<anim::ClipData>();
        {
            anim::Binding b_ov;
            b_ov.path = h("override_only");
            b_ov.attribute = h("m_Color.a");
            b_ov.type_id = 212;
            b_ov.first_curve = 0;
            dov->bindings = {b_ov};
            dov->constants = {0.25f};
        }
        AnimationClip* clip_ov = make_clip("OverrideClip", 1.0f, true, dov);

        anim::StateMachine sm23;
        anim::State s0 = state("S0", 0);
        anim::State s1 = state("S1", 1);
        s0.transitions.push_back(go_to(1, {when("Swap")}));
        sm23.states = {s0, s1};
        RuntimeAnimatorController* ctrl23 =
            make_ctrl({clip0, clip1}, {param("Swap", anim::kParamBool)}, {sm23}, {anim::Layer{}});
        auto* a23 = new Animator();
        root23->add_component(a23);
        a23->controller = ctrl23;
        a23->ensure_initialized();

        dup_a->transform()->local_rotation = {0, 0, 0, 1};
        dup_b->transform()->local_rotation = {0, 0, 0, 1};
        empty_leaf->transform()->local_position = {1.0f, 0.0f, 0.0f};
        deep_b->transform()->local_position = {2.0f, 0.0f, 0.0f};
        step(1, 0.1f);
        const Quaternion q90 = anim::euler_degrees({0, 0, 90});
        const Quaternion da_q = dup_a->transform()->local_rotation;
        const Quaternion db_q = dup_b->transform()->local_rotation;
        expect(std::fabs(da_q.x * q90.x + da_q.y * q90.y + da_q.z * q90.z + da_q.w * q90.w) > 0.9999f &&
                   near(db_q.w, 1.0f) && near(db_q.z, 0.0f),
               "fast-bind: filtered path walk binds first same-named sibling and leaves second untouched");
        expect(near(empty_leaf->transform()->local_position.x, 5.0f) &&
                   near(deep_b->transform()->local_position.x, 7.0f),
               "fast-bind: filtered path walk resolves empty-prefix ('empty_leaf') and empty-segment ('A//B') paths");

        // Switch to S1 (QuatClip): drives dup_a to 180 deg and restores empty_leaf/deep_b to their bound defaults (1, 2).
        anim::set_bool(a23, int32_t(h("Swap")), true);
        step(1, 0.1f);
        const Quaternion q180 = anim::euler_degrees({0, 0, 180});
        const Quaternion da_q1 = dup_a->transform()->local_rotation;
        expect(std::fabs(da_q1.x * q180.x + da_q1.y * q180.y + da_q1.z * q180.z + da_q1.w * q180.w) > 0.9999f &&
                   near(empty_leaf->transform()->local_position.x, 1.0f) &&
                   near(deep_b->transform()->local_position.x, 2.0f),
               "fast-bind: Euler and Quaternion bindings share one Rotation slot and write-defaults restores rest");

        // Mid-flight swap to AnimatorOverrideController replacing clip1 with clip_ov (new path not in base plan).
        auto* ov23 = new RuntimeAnimatorController(ClassID::AnimatorOverrideController);
        ov23->base_controller = ctrl23;
        ov23->overrides = {{clip1, clip_ov}};
        anim::set_controller(a23, ov23);
        step(1, 0.1f);
        expect(current_state(a23) == h("S1") && near(extra_sr->color.a, 0.25f),
               "fast-bind: mid-flight AnimatorOverrideController lazily resolves new paths while keeping state");

        // Pooled deactivate -> mutate scene defaults -> reactivate rebinds with fresh defaults and reset state.
        anim::set_controller(a23, ctrl23);
        step(1, 0.1f);
        player::set_active(root23, false);
        step(1, 0.1f);
        expect(a23->runtime == nullptr, "fast-bind: SetActive(false) drops runtime (recycled) when !keep_state_on_disable");
        empty_leaf->transform()->local_position = {11.0f, 0.0f, 0.0f};
        player::set_active(root23, true);
        step(1, 0.1f);  // enters S0 (fresh state), captures new default 11.0 for empty_leaf, writes 5.0
        expect(current_state(a23) == h("S0") && near(empty_leaf->transform()->local_position.x, 5.0f),
               "fast-bind: pooled reactivation resets to entry state and binds cleanly");
        anim::set_bool(a23, int32_t(h("Swap")), true);
        step(1, 0.1f);  // switches to S1 -> write-defaults must restore the newly captured 11.0 (not stale 1.0!)
        expect(near(empty_leaf->transform()->local_position.x, 11.0f),
               "fast-bind: pooled reactivation captures mutated scene defaults rather than stale pooled slots");

        // 23c. Lazy collect_renderers(): start at culling_mode=0 (AlwaysAnimate), switch to 2 (CullCompletely) mid-run.
        GameObject* cam23_go = make_go("cam23", nullptr);
        auto* cam23 = new Camera();
        cam23->orthographic = true;
        cam23->orthographic_size = 5.0f;
        cam23->culling_mask = 0xffffffffu;
        cam23_go->add_component(cam23);
        player::state.screen_width = 100;
        player::state.screen_height = 100;

        extra->transform()->set_local_position({100.0f, 0.0f, 0.0f});  // off-screen
        anim::StateInfo before_cull{}, after_cull{}, after_vis{};
        anim::state_info(a23, 0, false, &before_cull);
        a23->culling_mode = 2;  // CullCompletely switched on after initial AlwaysAnimate bind
        step(1, 0.2f);
        anim::state_info(a23, 0, false, &after_cull);
        expect(near(after_cull.normalized_time, before_cull.normalized_time),
               "fast-bind: switching culling_mode 0 -> 2 lazily collects renderers and culls off-screen Animator");
        extra->transform()->set_local_position({0.0f, 0.0f, 0.0f});  // move renderer back into camera view
        step(1, 0.2f);
        anim::state_info(a23, 0, false, &after_vis);
        expect(after_vis.normalized_time > after_cull.normalized_time + 0.1f,
               "fast-bind: moving lazily-collected renderer into camera view resumes Animator");

        retire_object(cam23);
        retire_object(cam23_go);
        retire_object(a23);
        retire_object(extra_sr);
        retire_object(extra);
        retire_object(deep_b);
        retire_object(mid_empty);
        retire_object(mid_a);
        retire_object(dup_b);
        retire_object(dup_a);
        retire_object(empty_leaf);
        retire_object(empty_mid);
        retire_object(root23);
        flush_graveyard();
        delete ov23;
        delete ctrl23;
        delete clip_ov;
        delete clip1;
        delete clip0;
    }

    // 24. Review regressions for compiled binding plan, bind-time hierarchy/renderer snapshots,
    //     unresolved script retry on Rebind, registered getter target invalidation, runtime pool isolation,
    //     and controller plan lifetime.
    {
        auto pos_binding = [](const char* path) {
            anim::Binding b;
            b.path = h(path);
            b.type_id = 4;
            b.attribute = anim::kTransformPosition;
            b.curves = 3;
            return b;
        };
        auto prop_binding = [](const char* path, int32_t type, const char* attribute) {
            anim::Binding b;
            b.path = h(path);
            b.type_id = type;
            b.attribute = h(attribute);
            return b;
        };
        auto one_state = [](std::initializer_list<AnimationClip*> clips) {
            anim::StateMachine machine;
            machine.states = {state("Loop", 0)};
            return make_ctrl(clips, {}, {machine}, {anim::Layer{}});
        };

        // 24a. Late override clip binds against the bind-time hierarchy snapshot (before rename/add).
        {
            auto* base_clip = make_clip("base", 1, true, std::make_shared<anim::ClipData>());
            auto* ctrl24 = one_state({base_clip});
            auto* a24 = make_animator("late override", ctrl24);
            auto* root24 = a24->game_object->transform();
            auto* original = make_go("original", root24)->transform();
            anim::update_one(a24, 0.1f);
            original->game_object->name = "renamed";
            auto* replacement = make_go("original", root24)->transform();
            auto* late = make_go("late", root24)->transform();

            auto data = std::make_shared<anim::ClipData>();
            data->bindings = {pos_binding("original"), pos_binding("late")};
            data->bindings[1].first_curve = 3;
            data->constants = {5, 0, 0, 7, 0, 0};
            auto* clip = make_clip("override", 1, true, data);
            auto* ov = new RuntimeAnimatorController(ClassID::AnimatorOverrideController);
            ov->base_controller = ctrl24;
            ov->overrides = {{base_clip, clip}};
            anim::set_controller(a24, ov);
            anim::update_one(a24, 0.1f);
            expect(near(original->local_position.x, 5) && near(replacement->local_position.x, 0) &&
                       near(late->local_position.x, 0),
                   "repro #362: late override uses the hierarchy from the original bind");
            anim::rebind(a24);
            anim::update_one(a24, 0.1f);
            expect(near(original->local_position.x, 0) && near(replacement->local_position.x, 5) &&
                       near(late->local_position.x, 7),
                   "repro #362: explicit rebind observes the new hierarchy");
            retire_object(a24);
            retire_object(late->game_object);
            retire_object(replacement->game_object);
            retire_object(original->game_object);
            retire_object(root24->game_object);
            retire_object(ov);
            retire_object(ctrl24);
            retire_object(clip);
            retire_object(base_clip);
            flush_graveyard();
        }

        // 24b. Renderer added after initial AlwaysAnimate bind is not picked up on culling_mode switch until Rebind.
        {
            auto* clip = make_clip("culling", 1, true, std::make_shared<anim::ClipData>());
            auto* ctrl24 = one_state({clip});
            auto* a24 = make_animator("late renderer", ctrl24);
            auto* cam_go = make_go("camera24", nullptr);
            auto* camera = new Camera();
            cam_go->add_component(camera);
            auto* renderer_go = make_go("renderer", a24->game_object->transform());
            anim::update_one(a24, 0.1f);
            anim::StateInfo before{}, after{};
            anim::state_info(a24, 0, false, &before);
            renderer_go->add_component(new render::SpriteRenderer());
            a24->culling_mode = 2;
            anim::update_one(a24, 0.2f);
            anim::state_info(a24, 0, false, &after);
            expect(near(before.normalized_time, after.normalized_time),
                   "repro #362: culling uses the renderer list from the original bind");
            retire_object(camera);
            retire_object(cam_go);
            retire_object(a24);
            retire_object(renderer_go);
            retire_object(ctrl24);
            retire_object(clip);
            flush_graveyard();
        }

        // 24c. Animator.Rebind() retries a MonoScript PPtr that was initially unresolved.
        {
            std::vector<uint8_t> metadata;
            auto u32 = [&](uint32_t x) {
                for (int i = 0; i != 4; ++i) metadata.push_back(uint8_t(x >> (8 * i)));
            };
            const char version[] = "6000.0.60f1";
            metadata.insert(metadata.end(), version, version + sizeof version);
            u32(5);
            metadata.push_back(0);
            u32(1);
            u32(115);  // MonoScript
            metadata.insert(metadata.end(), {0, 255, 255});
            metadata.resize(metadata.size() + 16, 0);
            u32(1);
            while (metadata.size() % 4) metadata.push_back(0);
            u32(1); u32(0);
            u32(0); u32(4); u32(0);
            u32(0); u32(0); metadata.push_back(0);
            const uint32_t offset = uint32_t(metadata.size()) + 20;
            std::vector<uint8_t> bytes;
            for (uint32_t n : {uint32_t(metadata.size()), offset + 4, 17u, offset})
                for (int i = 3; i >= 0; --i) bytes.push_back(uint8_t(n >> (8 * i)));
            bytes.resize(20, 0);
            bytes.insert(bytes.end(), metadata.begin(), metadata.end());
            bytes.resize(offset + 4, 0);
            auto file = serialize::SerializedFile::open(std::make_unique<serialize::MemoryFile>(std::move(bytes)),
                                                        "level99", nullptr);
            expect(file != nullptr, "repro #362: synthetic scene file opened");
            if (file) {
                file->release_object_table();
                static int script_tag = 0;
                static float script_val = 0;
                script_val = 0;
                auto* klass = reinterpret_cast<Il2CppClass*>(&script_tag);
                anim::register_float_property(114, "m_ReviewScript",
                                              +[](Component*) { return script_val; },
                                              +[](Component*, float v) { script_val = v; });
                auto data = std::make_shared<anim::ClipData>();
                data->file = file.get();
                data->bindings = {prop_binding("script", 114, "m_ReviewScript")};
                data->bindings[0].script_path_id = 1;
                data->constants = {42};
                auto* clip = make_clip("uses late MonoScript", 1, true, data);
                auto* ctrl24 = one_state({clip});
                auto* a24 = make_animator("late script", ctrl24);
                auto* go = make_go("script", a24->game_object->transform());
                auto* behaviour = new MonoBehaviour();
                behaviour->managed_class.store(klass);
                go->add_component(behaviour);
                anim::update_one(a24, 0.1f);
                expect(near(script_val, 0), "repro #362: initial missing MonoScript leaves the property alone");
                expect(file->ensure_object_table(), "repro #362: synthetic scene table reopened");
                assets::SceneLoadScope scope(file.get());
                auto* script = new MonoScript();
                script->name = "LateScript";
                script->script_class = klass;
                assets::adopt({file.get(), file->find(1)}, script);
                expect(data->resolve(0, 1) == script, "repro #362: reopened script reference resolves");
                anim::rebind(a24);
                anim::update_one(a24, 0.1f);
                expect(near(script_val, 42), "repro #362: explicit rebind retries an initially unresolved script");
                retire_object(behaviour);
                retire_object(go);
                retire_object(a24);
                retire_object(ctrl24);
                retire_object(clip);
                assets::forget_object(script);
                retire_object(script);
                flush_graveyard();
            }
        }

        // 24d. Reused write target retired by a registered getter whose value compares equal.
        {
            static bool retire_on_get = false;
            static render::SpriteRenderer* replacement_sr = nullptr;
            retire_on_get = false;
            replacement_sr = nullptr;
            anim::register_float_property(212, "m_ReviewProbe",
                                          +[](Component* c) {
                                              if (retire_on_get) {
                                                  retire_on_get = false;
                                                  const int32_t id = c->instance_id;
                                                  retire_object(c);
                                                  expect(set_instance_id(replacement_sr, id),
                                                         "repro #362: replacement acquired old target ID");
                                              }
                                              return 1.0f;
                                          },
                                          +[](Component*, float) {});
            auto data = std::make_shared<anim::ClipData>();
            data->bindings = {prop_binding("", 212, "m_ReviewProbe"), prop_binding("", 212, "m_Color.a")};
            data->bindings[1].first_curve = 1;
            data->constants = {1, 0.25f};
            auto* clip = make_clip("consecutive slots", 1, true, data);
            auto* ctrl24 = one_state({clip});
            auto* a24 = make_animator("target reuse", ctrl24);
            auto* original = new render::SpriteRenderer();
            a24->game_object->add_component(original);
            anim::update_one(a24, 0.1f);
            original->color.a = 0.75f;
            replacement_sr = new render::SpriteRenderer();
            a24->game_object->add_component(replacement_sr);
            replacement_sr->color.a = 1.0f;
            retire_on_get = true;
            anim::update_one(a24, 0.1f);
            expect(near(original->color.a, 0.75f) && near(replacement_sr->color.a, 0.25f),
                   "repro #362: each slot resolves current target after a registered getter");
            retire_object(replacement_sr);
            retire_object(a24);
            retire_object(ctrl24);
            retire_object(clip);
            flush_graveyard();
        }

        // 24e. Real CRC32 path collision (first depth-first wins) + clip unload/repopulate + per-clip PPtrs.
        {
            const char* a_name = "15794922237263109850";
            const char* b_name = "16677473087683584034";
            expect(h(a_name) == h(b_name), "repro #362: test names share a real CRC32 collision");
            auto data = std::make_shared<anim::ClipData>();
            data->bindings = {pos_binding(b_name), pos_binding("Missing")};
            data->bindings[1].first_curve = 3;
            data->constants = {3, 0, 0, 5, 0, 0};
            auto* clip = make_clip("collision", 1, true, data);
            auto* ctrl24 = one_state({clip});
            auto* a24 = make_animator("collision", ctrl24);
            auto* root24 = a24->game_object->transform();
            auto* first = make_go(a_name, root24)->transform();
            auto* second = make_go(b_name, root24)->transform();
            anim::update_one(a24, 0.1f);
            expect(near(first->local_position.x, 3) && near(second->local_position.x, 0),
                   "repro #362: first depth-first path wins CRC collision");
            auto* late = make_go("Missing", root24)->transform();
            anim::update_one(a24, 0.1f);
            expect(near(late->local_position.x, 0), "repro #362: existing clip keeps unbound path until rebind");
            anim::rebind(a24);
            anim::update_one(a24, 0.1f);
            expect(near(late->local_position.x, 5), "repro #362: rebind resolves formerly missing path");
            retire_object(a24);
            retire_object(late->game_object);
            retire_object(second->game_object);
            retire_object(first->game_object);
            retire_object(root24->game_object);
            retire_object(ctrl24);
            retire_object(clip);
            flush_graveyard();
        }

        // 24f. Clip unload and repopulate in controller->clips.
        {
            auto data = std::make_shared<anim::ClipData>();
            data->bindings = {pos_binding("original")};
            data->constants = {3, 0, 0};
            auto* clip = make_clip("old clip", 1, true, data);
            auto* ctrl24 = one_state({clip});
            auto* a24 = make_animator("clip reload", ctrl24);
            auto* root24 = a24->game_object->transform();
            auto* original = make_go("original", root24)->transform();
            auto* replacement = make_go("replacement", root24)->transform();
            anim::update_one(a24, 0.1f);
            expect(near(original->local_position.x, 3), "repro #362: original clip binds");
            retire_object(clip);
            flush_graveyard();
            expect(ctrl24->clips[0] == nullptr, "repro #362: clip destruction clears controller entry");
            anim::rebind(a24);
            anim::update_one(a24, 0.1f);
            expect(near(original->local_position.x, 0), "repro #362: rebind after unload clears old clip writes");
            auto replacement_data = std::make_shared<anim::ClipData>();
            replacement_data->bindings = {pos_binding("replacement")};
            replacement_data->constants = {7, 0, 0};
            auto* repl_clip = make_clip("replacement clip", 1, true, replacement_data);
            ctrl24->clips[0] = repl_clip;
            anim::update_one(a24, 0.1f);
            expect(near(replacement->local_position.x, 7), "repro #362: new clip binds lazily after load");
            anim::rebind(a24);
            anim::update_one(a24, 0.1f);
            expect(near(replacement->local_position.x, 7), "repro #362: rebind uses replacement clip");
            retire_object(a24);
            retire_object(replacement->game_object);
            retire_object(original->game_object);
            retire_object(root24->game_object);
            retire_object(ctrl24);
            retire_object(repl_clip);
            flush_graveyard();
        }

        // 24g. Shared slot preserves per-clip PPtr mapping and first_curve.
        {
            auto* first = new render::Sprite();
            auto* second = new render::Sprite();
            auto make_pptr_clip = [&](const char* name, render::Sprite* sprite, uint32_t first_curve) {
                auto data = std::make_shared<anim::ClipData>();
                auto b = prop_binding("rendered child", 212, "m_Sprite");
                b.custom_type = anim::kCustomSpriteRenderer;
                b.is_pptr = true;
                b.first_curve = first_curve;
                data->bindings = {b};
                data->constants.resize(first_curve + 1, 0);
                data->pptrs.resize(1);
                data->pptr_ids = {sprite->instance_id};
                data->pptr_resolved = {1};
                return make_clip(name, 1, true, data);
            };
            auto* c0 = make_pptr_clip("first PPtr", first, 0);
            auto* c1 = make_pptr_clip("second PPtr", second, 1);
            anim::StateMachine machine;
            auto initial = state("First", 0);
            initial.transitions = {go_to(1, {when("Swap")})};
            machine.states = {initial, state("Second", 1)};
            auto* ctrl24 = make_ctrl({c0, c1}, {param("Swap", anim::kParamBool)}, {machine}, {anim::Layer{}});
            auto* a24 = make_animator("PPtr bindings", ctrl24);
            auto* sr24 = new render::SpriteRenderer();
            auto* child24 = make_go("rendered child", a24->game_object->transform());
            child24->add_component(sr24);
            anim::update_one(a24, 0.1f);
            expect(sr24->sprite == first, "repro #362: first clip resolves its own object curve");
            anim::set_bool(a24, int32_t(h("Swap")), true);
            anim::update_one(a24, 0.1f);
            expect(sr24->sprite == second, "repro #362: shared slot preserves second clip PPtr and curve index");
            retire_object(a24);
            retire_object(sr24);
            retire_object(child24);
            retire_object(ctrl24);
            retire_object(c1);
            retire_object(c0);
            retire_object(second);
            retire_object(first);
            flush_graveyard();
        }

        // 24h. Runtime pool isolation + destroyed controller frees its cached binding plan.
        {
            auto data = std::make_shared<anim::ClipData>();
            data->bindings = {pos_binding("target")};
            data->constants = {5, 0, 0};
            auto* clip = make_clip("pool clip", 1, true, data);
            auto* empty_clip = make_clip("empty", 1, true, std::make_shared<anim::ClipData>());
            anim::StateMachine machine;
            machine.states = {state("Loop", 0), state("Empty", 1)};
            anim::Layer other_layer;
            other_layer.default_weight = 0.2f;
            auto p = param("Float", anim::kParamFloat);
            p.default_float = 0.3f;
            auto n = param("Int", anim::kParamInt);
            n.default_int = 7;
            auto* ctrl24 = make_ctrl({clip, empty_clip},
                                     {p, n, param("Bool", anim::kParamBool), param("Trigger", anim::kParamTrigger)},
                                     {machine}, {anim::Layer{}, other_layer});
            auto* donor = make_animator("pool donor", ctrl24);
            auto* source = make_go("target", donor->game_object->transform())->transform();
            source->local_position.x = 2;
            anim::update_one(donor, 0.35f);
            std::weak_ptr<const void> plan_weak = ctrl24->binding_plan;
            expect(!plan_weak.expired(), "repro #362: controller binding plan is cached while controller lives");
            anim::set_float(donor, int32_t(h("Float")), 8);
            anim::set_int(donor, int32_t(h("Int")), 9);
            anim::set_bool(donor, int32_t(h("Bool")), true);
            anim::set_trigger(donor, int32_t(h("Trigger")), true);
            anim::set_layer_weight(donor, 1, 0.8f);
            donor->keep_state_on_disable = true;
            player::set_active(donor->game_object, false);
            step(1, 0.1f);
            anim::StateInfo timing{};
            anim::state_info(donor, 0, false, &timing);
            expect(donor->runtime && near(timing.normalized_time, 0.35f) && near(anim::layer_weight(donor, 1), 0.8f) &&
                       near(anim::get_float(donor, int32_t(h("Float"))), 8),
                   "repro #362: keep state preserves donor runtime, time, weights and parameters");
            player::set_active(donor->game_object, true);
            anim::update_one(donor, 0.1f);
            donor->keep_state_on_disable = false;
            donor->write_defaults_on_disable = true;
            const void* donor_rt = donor->runtime.get();
            player::set_active(donor->game_object, false);
            step(1, 0.1f);
            expect(!donor->runtime, "repro #362: deactivated donor releases its runtime");
            retire_object(donor);
            retire_object(source->game_object);
            flush_graveyard();

            auto* receiver = make_animator("pool receiver", ctrl24);
            expect(receiver->runtime.get() == donor_rt, "repro #362: receiver reuses pooled runtime");
            auto* target = make_go("target", receiver->game_object->transform())->transform();
            target->local_position.x = 11;
            anim::state_info(receiver, 0, false, &timing);
            expect(near(timing.normalized_time, 0) && near(anim::layer_weight(receiver, 1), 0.2f) &&
                       near(anim::get_float(receiver, int32_t(h("Float"))), 0.3f) &&
                       anim::get_int(receiver, int32_t(h("Int"))) == 7 &&
                       !anim::get_bool(receiver, int32_t(h("Bool"))) && !anim::get_bool(receiver, int32_t(h("Trigger"))),
                   "repro #362: receiver starts with clean defaults after donor is destroyed");
            anim::update_one(receiver, 0.1f);
            anim::write_defaults(receiver);
            expect(near(target->local_position.x, 11), "repro #362: receiver captures its own write-defaults value");

            retire_object(receiver);
            retire_object(target->game_object);
            retire_object(ctrl24);
            flush_graveyard();
            expect(plan_weak.expired(), "repro #362: destroyed controller releases its cached binding plan");
            retire_object(empty_clip);
            retire_object(clip);
            flush_graveyard();
        }
    }

    // 25. anim::clip_weights(): single-clip fast path (steady + transition) and reusable output buffer.
    {
        auto* cw_a = event_clip("CW_A", 1.0f, true, {});
        auto* cw_b = event_clip("CW_B", 1.0f, true, {});
        anim::StateMachine sm;
        sm.states = {state("A", 0), state("B", 1)};
        auto* cw_ctrl = make_ctrl({cw_a, cw_b}, {}, {sm}, {anim::Layer{}});
        auto* cw_anim = make_animator("clip-weights", cw_ctrl);
        step(1, 0.0f);

        std::vector<anim::ClipWeight> out;
        anim::clip_weights(cw_anim, 0, false, out);
        expect(out.size() == 1 && out[0].clip == cw_a && near(out[0].weight, 1.0f),
               "clip_weights: single-clip steady state returns weight 1");

        // Reusing `out` for next clip when not in transition clears previous results.
        anim::clip_weights(cw_anim, 0, true, out);
        expect(out.empty(), "clip_weights: next clip is empty outside transition and clears reused buffer");

        // Mid-transition single-clip weights: current = 1 - progress, next = progress.
        anim::cross_fade(cw_anim, int32_t(h("B")), 1.0f, 0, 0.0f, 0.25f, false);
        step(1, 0.0f);
        anim::clip_weights(cw_anim, 0, false, out);
        expect(out.size() == 1 && out[0].clip == cw_a && near(out[0].weight, 0.75f),
               "clip_weights: current clip weight during transition is 1 - progress");
        anim::clip_weights(cw_anim, 0, true, out);
        expect(out.size() == 1 && out[0].clip == cw_b && near(out[0].weight, 0.25f),
               "clip_weights: next clip weight during transition is progress");

        retire_object(cw_anim);
        retire_object(cw_ctrl);
        retire_object(cw_b);
        retire_object(cw_a);
        flush_graveyard();
    }

    // 26. Fast-eval paths: fixed-update tracking, wrote_is_def + WriteDefaults overwrite, flush_graveyard target
    //     and PPtr cache invalidation, and single-clip -> WriteDefaults=false handoff.
    {
        auto pos_binding = [](const char* path) {
            anim::Binding b;
            b.path = path[0] ? h(path) : 0;
            b.type_id = 4;
            b.attribute = anim::kTransformPosition;
            b.curves = 3;
            return b;
        };
        auto sprite_binding = [](const char* path) {
            anim::Binding b;
            b.path = path[0] ? h(path) : 0;
            b.type_id = 212;
            b.attribute = 0;
            b.custom_type = anim::kCustomSpriteRenderer;
            b.is_pptr = true;
            b.curves = 1;
            return b;
        };
        auto one_state = [](std::vector<AnimationClip*> clips) {
            anim::StateMachine sm;
            sm.states = {state("Only", 0)};
            return make_ctrl(std::move(clips), {}, {sm}, {anim::Layer{}});
        };

        // 26a. Active AnimatePhysics (update_mode == 1) count & update_fixed() gating.
        auto fx_data = std::make_shared<anim::ClipData>();
        fx_data->bindings = {pos_binding("")};
        add_streamed_curve(*fx_data, {{0.0f, 0.0f}, {1.0f, 10.0f}}, true);
        fx_data->constants = {0.0f, 0.0f};
        auto* fx_clip = make_clip("FX", 1.0f, true, fx_data);
        auto* fx_ctrl = one_state({fx_clip});
        auto* fx_anim = make_animator("fixed-mode", fx_ctrl);
        Transform* fx_t = fx_anim->game_object->transform();
        const size_t fixed_before = anim::active_fixed_animator_count();
        anim::update(0.0f, 0.0f, 1.0f);
        expect(anim::active_fixed_animator_count() == fixed_before,
               "fast-eval: Normal-mode Animator does not increment active_fixed_animator_count");

        fx_anim->update_mode = 1;
        anim::update_mode_changed(fx_anim);
        expect(anim::active_fixed_animator_count() == fixed_before + 1,
               "fast-eval: switching to AnimatePhysics increments active_fixed_animator_count");
        anim::update_fixed(0.5f, 1.0f);
        expect(near(fx_t->local_position.x, 5.0f),
               "fast-eval: AnimatePhysics Animator advances during update_fixed()");

        fx_anim->update_mode = 0;
        anim::update_mode_changed(fx_anim);
        expect(anim::active_fixed_animator_count() == fixed_before,
               "fast-eval: switching back to Normal decrements active_fixed_animator_count");
        anim::update_fixed(0.25f, 1.0f);
        expect(near(fx_t->local_position.x, 5.0f),
               "fast-eval: Normal-mode Animator does not advance during update_fixed()");

        retire_object(fx_anim);
        retire_object(fx_ctrl);
        retire_object(fx_clip);
        flush_graveyard();

        // 26b. wrote_is_def fast path still enforces WriteDefaults over external mutations, survives flush_graveyard(),
        //      and preserves hold/wrote state when transitioning to a write_defaults=false state.
        auto clip_a_data = std::make_shared<anim::ClipData>();
        clip_a_data->bindings = {pos_binding("ChildA")};
        clip_a_data->constants = {2.0f, 0.0f, 0.0f};
        auto* clip_a = make_clip("OnlyA", 1.0f, true, clip_a_data);

        auto clip_b_data = std::make_shared<anim::ClipData>();
        clip_b_data->bindings = {pos_binding("ChildB")};
        clip_b_data->constants = {7.0f, 0.0f, 0.0f};
        auto* clip_b = make_clip("OnlyB", 1.0f, true, clip_b_data);

        auto clip_empty_data = std::make_shared<anim::ClipData>();
        auto* clip_empty = make_clip("Empty", 1.0f, true, clip_empty_data);

        anim::StateMachine sm26;
        anim::State st_a = state("A", 0);
        st_a.write_defaults = true;
        anim::State st_nowd = state("NoWD", 2);
        st_nowd.write_defaults = false;
        anim::State st_b = state("B", 1);
        st_b.write_defaults = true;
        sm26.states = {st_a, st_nowd, st_b};
        auto* ctrl26 = make_ctrl({clip_a, clip_b, clip_empty}, {}, {sm26}, {anim::Layer{}});
        auto* anim26 = make_animator("wd-fast", ctrl26);
        auto* child_a = make_go("ChildA", anim26->game_object->transform());
        auto* child_b = make_go("ChildB", anim26->game_object->transform());
        child_a->transform()->local_position.x = 1.0f;
        child_b->transform()->local_position.x = 3.0f;

        // Two frames in A: ChildA is animated (2.0), ChildB settles into wrote_is_def (default 3.0).
        anim::update_one(anim26, 0.1f);
        anim::update_one(anim26, 0.1f);
        expect(near(child_a->transform()->local_position.x, 2.0f) && near(child_b->transform()->local_position.x, 3.0f),
               "fast-eval: single-clip steady state writes animated ChildA and default ChildB");

        // External script mutates ChildB while ChildB is on the wrote_is_def fast path; WriteDefaults must restore it.
        child_b->transform()->set_local_position({99.0f, 0.0f, 0.0f});
        anim::update_one(anim26, 0.1f);
        expect(near(child_b->transform()->local_position.x, 3.0f),
               "fast-eval: wrote_is_def fast path still restores WriteDefaults after external mutation");

        // Trigger a real graveyard flush (bumps graveyard_flush_epoch) and verify cached target pointers refresh cleanly.
        auto* dummy_go = new GameObject();
        retire_object(dummy_go);
        flush_graveyard();
        child_b->transform()->set_local_position({77.0f, 0.0f, 0.0f});
        anim::update_one(anim26, 0.1f);
        expect(near(child_b->transform()->local_position.x, 3.0f),
               "fast-eval: slot target cache refreshes cleanly after flush_graveyard()");

        // Retiring ChildB mid-run does not crash and leaves ChildA animating cleanly.
        retire_object(child_b);
        anim::update_one(anim26, 0.1f);
        expect(near(child_a->transform()->local_position.x, 2.0f),
               "fast-eval: retired slot target is skipped safely before graveyard flush");
        flush_graveyard();
        anim::update_one(anim26, 0.1f);
        expect(near(child_a->transform()->local_position.x, 2.0f),
               "fast-eval: retired slot target stays skipped safely after graveyard flush");

        // Transitioning to NoWD leaves ChildA at 2.0 (doesn't revert) and respects subsequent external writes.
        anim::play(anim26, int32_t(h("NoWD")), 0, 0.0f, false);
        anim::update_one(anim26, 0.1f);
        expect(near(child_a->transform()->local_position.x, 2.0f),
               "fast-eval: single-clip -> write_defaults=false preserves last pose");

        retire_object(anim26);
        retire_object(child_a);
        retire_object(ctrl26);
        retire_object(clip_empty);
        retire_object(clip_b);
        retire_object(clip_a);
        flush_graveyard();

        // 26c. Fast PPtr cache handles sprite retirement + flush_graveyard cleanly.
        auto* sp_live = new render::Sprite();
        auto sp_data = std::make_shared<anim::ClipData>();
        sp_data->bindings = {sprite_binding("")};
        sp_data->constants = {0.0f};
        sp_data->pptrs = {{0, 1}};
        sp_data->pptr_ids = {sp_live->instance_id};
        sp_data->pptr_resolved = {1};
        auto* sp_clip = make_clip("PPtrFast", 1.0f, true, sp_data);
        auto* sp_ctrl = one_state({sp_clip});
        auto* sp_anim = make_animator("pptr-fast", sp_ctrl);
        auto* sp_sr = new render::SpriteRenderer();
        sp_anim->game_object->add_component(sp_sr);

        anim::update_one(sp_anim, 0.1f);
        expect(sp_sr->sprite == sp_live, "fast-eval: PPtr fast path binds live sprite");
        anim::update_one(sp_anim, 0.1f);
        expect(sp_sr->sprite == sp_live, "fast-eval: PPtr fast path keeps live sprite on cached hit");
        retire_object(sp_live);
        flush_graveyard();
        anim::update_one(sp_anim, 0.1f);
        expect(sp_sr->sprite == nullptr, "fast-eval: PPtr fast path clears sprite after retirement and flush");

        retire_object(sp_anim);
        retire_object(sp_sr);
        retire_object(sp_ctrl);
        retire_object(sp_clip);
        flush_graveyard();

        // 26d. Animation events fire exactly once during a single-layer fade into an empty state
        //      (motions.list.size() == 1 with c.weight < 1.0 falls through from the fast path to the general loop).
        {
            auto ev_data = std::make_shared<anim::ClipData>();
            ev_data->bindings = {pos_binding("")};
            ev_data->constants = {1.0f, 0.0f, 0.0f};
            anim::Event ev;
            ev.time = 0.5f;
            ev.function = "fade_hit";
            ev.message_options = 1;
            ev_data->events.push_back(ev);
            auto* ev_clip = make_clip("EvFade", 1.0f, false, ev_data);

            anim::State st_play = state("Play", 0);
            anim::State st_empty;
            st_empty.name_hash = h("Empty");
            st_empty.full_path_hash = h("Base Layer.Empty");
            anim::StateMachine sm_ev;
            sm_ev.states = {st_play, st_empty};
            auto* ev_ctrl = make_ctrl({ev_clip}, {}, {sm_ev}, {anim::Layer{}});
            auto* ev_anim = make_animator("fade-ev", ev_ctrl);

            static int fade_hit_count = 0;
            fade_hit_count = 0;
            anim::set_event_observer_for_test([](GameObject*, const anim::Event& e) {
                if (e.function == "fade_hit") fade_hit_count++;
            });

            anim::update_one(ev_anim, 0.0f);  // bind at nt = 0
            anim::cross_fade(ev_anim, int32_t(h("Empty")), 1.0f, 0, 0.0f, 0.0f, false);
            anim::update_one(ev_anim, 0.4f);  // nt = 0.4 (still before 0.5 event)
            expect(fade_hit_count == 0, "fast-eval: fade into empty state has not fired event before event time");
            anim::update_one(ev_anim, 0.2f);  // nt = 0.6 (crosses 0.5 event mid-fade with weight 0.4 < 1.0)
            expect(fade_hit_count == 1,
                   "fast-eval: single-layer fade into empty state fires crossed animation event exactly once");

            anim::set_event_observer_for_test(on_event);
            retire_object(ev_anim);
            retire_object(ev_ctrl);
            retire_object(ev_clip);
            flush_graveyard();
        }

        // 26e. Animated camera movement in an earlier Animator updates culling visibility for a later
        //      CullCompletely Animator in the same anim::update() pass (no stale cached camera rects).
        {
            player::state.screen_width = 100;
            player::state.screen_height = 100;

            auto* cam_go = make_go("cull-live-cam", nullptr);
            auto* cam = new Camera();
            cam->orthographic = true;
            cam->orthographic_size = 5.0f;
            cam->culling_mask = 0xffffffffu;
            cam_go->add_component(cam);

            // 1) Earlier CullCompletely Animator at x=0: populates CullingCache on every anim::update() call.
            auto* probe_clip = make_clip("Probe", 1.0f, true, std::make_shared<anim::ClipData>());
            auto* probe_ctrl = one_state({probe_clip});
            auto* probe_anim = make_animator("cull-probe", probe_ctrl);
            probe_anim->culling_mode = 2;
            auto* probe_sr = new render::SpriteRenderer();
            probe_anim->game_object->add_component(probe_sr);

            // 2) Middle AlwaysAnimate Animator: moves cam_go from x=0 to x=50 without running scripts.
            auto stay_data = std::make_shared<anim::ClipData>();
            stay_data->bindings = {pos_binding("")};
            stay_data->constants = {0.0f, 0.0f, 0.0f};
            auto* stay_clip = make_clip("CamStay", 1.0f, true, stay_data);

            auto move_data = std::make_shared<anim::ClipData>();
            move_data->bindings = {pos_binding("")};
            move_data->constants = {50.0f, 0.0f, 0.0f};
            auto* move_clip = make_clip("CamMove", 1.0f, true, move_data);

            anim::StateMachine sm_cam;
            sm_cam.states = {state("Stay", 0), state("Move", 1)};
            auto* cam_ctrl = make_ctrl({stay_clip, move_clip}, {}, {sm_cam}, {anim::Layer{}});
            auto* cam_anim = new Animator();
            cam_anim->controller = cam_ctrl;
            cam_go->add_component(cam_anim);

            // 3) Later CullCompletely Animator at x=50: off-screen when cam is at 0, on-screen once cam moves to 50.
            auto* target_clip = make_clip("Target", 1.0f, true, std::make_shared<anim::ClipData>());
            auto* target_ctrl = one_state({target_clip});
            auto* target_anim = make_animator("cull-target", target_ctrl);
            target_anim->culling_mode = 2;
            target_anim->game_object->transform()->local_position = {50.0f, 0.0f, 0.0f};
            auto* target_sr = new render::SpriteRenderer();
            target_anim->game_object->add_component(target_sr);

            // Frame 1: cam at x=0 -> target at x=50 is culled and does not advance.
            anim::StateInfo t0{}, t1{}, t2{};
            step(1, 0.2f);
            anim::state_info(target_anim, 0, false, &t0);
            step(1, 0.2f);
            anim::state_info(target_anim, 0, false, &t1);
            expect(near(t1.normalized_time, t0.normalized_time),
                   "fast-eval: off-screen CullCompletely Animator stays culled before camera moves");

            // Frame 2: cam_anim moves cam_go to x=50 in the same update() pass after probe_anim primed CullingCache.
            anim::play(cam_anim, int32_t(h("Move")), 0, 0.0f, false);
            step(1, 0.2f);
            anim::state_info(target_anim, 0, false, &t2);
            expect(near(cam_go->transform()->local_position.x, 50.0f) && t2.normalized_time > t1.normalized_time + 0.1f,
                   "fast-eval: CullCompletely Animator sees live camera movement from an earlier Animator in same pass");

            retire_object(target_sr);
            retire_object(target_anim);
            retire_object(target_ctrl);
            retire_object(target_clip);
            retire_object(cam_anim);
            retire_object(cam_ctrl);
            retire_object(move_clip);
            retire_object(stay_clip);
            retire_object(probe_sr);
            retire_object(probe_anim);
            retire_object(probe_ctrl);
            retire_object(probe_clip);
            retire_object(cam);
            retire_object(cam_go);
            flush_graveyard();
        }

        // 26f. Culled CullUpdateTransforms evaluation invalidates wrote_is_def when held value changes,
        //      so returning to a WriteDefaults state restores sb.hold to default before a later rest_value() blend.
        {
            player::state.screen_width = 100;
            player::state.screen_height = 100;

            auto* cam_go = make_go("cull-wd-cam", nullptr);
            auto* cam = new Camera();
            cam->orthographic = true;
            cam->orthographic_size = 5.0f;
            cam->culling_mask = 0xffffffffu;
            cam_go->add_component(cam);

            auto anim_x_data = std::make_shared<anim::ClipData>();
            anim_x_data->bindings = {pos_binding("ChildX")};
            anim_x_data->constants = {10.0f, 0.0f, 0.0f};
            auto* anim_x_clip = make_clip("AnimX", 1.0f, true, anim_x_data);
            auto* empty_clip = make_clip("EmptyWD", 1.0f, true, std::make_shared<anim::ClipData>());

            anim::State st_idle = state("Idle", 1);
            st_idle.write_defaults = true;
            anim::State st_move = state("Move", 0);
            st_move.write_defaults = true;
            anim::State st_hold = state("Hold", 1);
            st_hold.write_defaults = false;
            anim::StateMachine sm_wd;
            sm_wd.states = {st_idle, st_move, st_hold};
            auto* wd_ctrl = make_ctrl({anim_x_clip, empty_clip}, {}, {sm_wd}, {anim::Layer{}});
            auto* wd_anim = make_animator("cull-wd", wd_ctrl);
            wd_anim->culling_mode = 1;  // CullUpdateTransforms
            auto* wd_sr = new render::SpriteRenderer();
            wd_anim->game_object->add_component(wd_sr);
            auto* child_x = make_go("ChildX", wd_anim->game_object->transform());
            child_x->transform()->local_position.x = 3.0f;

            // 1) Visible in Idle (WriteDefaults=true, unanimated): sets wrote_is_def=true, hold=3, wrote=3.
            anim::update_one(wd_anim, 0.1f);
            expect(near(child_x->transform()->local_position.x, 3.0f),
                   "fast-eval: CullUpdateTransforms baseline holds default 3.0 in Idle");

            // 2) Move off-screen (write=false) and sample Move (animates ChildX to 10.0): updates hold=10,
            //    must clear wrote_is_def even though scene write is culled.
            wd_anim->game_object->transform()->set_local_position({100.0f, 0.0f, 0.0f});
            anim::play(wd_anim, int32_t(h("Move")), 0, 0.0f, false);
            anim::update_one(wd_anim, 0.1f);
            expect(near(child_x->transform()->local_position.x, 3.0f),
                   "fast-eval: CullUpdateTransforms skips scene write while off-screen");

            // 3) Return on-screen in Idle (WriteDefaults=true, unanimated): must restore hold=3.0 (not skip via stale wrote_is_def).
            wd_anim->game_object->transform()->set_local_position({0.0f, 0.0f, 0.0f});
            anim::play(wd_anim, int32_t(h("Idle")), 0, 0.0f, false);
            anim::update_one(wd_anim, 0.1f);

            // 4) Cross-fade Hold (wd=false) -> Idle (wd=true) at 0.5 progress (base_wd=0.5): rest_value() blends
            //    sb.hold with def (3.0). Stale hold=10.0 would produce 6.5; clean hold=3.0 keeps 3.0.
            anim::play(wd_anim, int32_t(h("Hold")), 0, 0.0f, false);
            anim::update_one(wd_anim, 0.0f);
            anim::cross_fade(wd_anim, int32_t(h("Idle")), 1.0f, 0, 0.0f, 0.5f, false);
            anim::update_one(wd_anim, 0.0f);
            expect(near(child_x->transform()->local_position.x, 3.0f),
                   "fast-eval: wrote_is_def cleared on culled evaluation so hold is restored to default 3.0");

            retire_object(child_x);
            retire_object(wd_sr);
            retire_object(wd_anim);
            retire_object(wd_ctrl);
            retire_object(empty_clip);
            retire_object(anim_x_clip);
            retire_object(cam);
            retire_object(cam_go);
            flush_graveyard();
        }
    }

    // 27. Per-Animator bind cache, override compiled plan, single-clip same-(clip, t) cache, FloatField, finalize().
    {
        auto pos_binding = [&](const char* path) {
            anim::Binding b;
            b.path = path && *path ? h(path) : 0;
            b.attribute = anim::kTransformPosition;
            b.type_id = 4;
            b.curves = 3;
            return b;
        };
        auto prop_binding = [&](const char* path, int32_t type_id, const char* attr) {
            anim::Binding b;
            b.path = path && *path ? h(path) : 0;
            b.attribute = h(attr);
            b.type_id = type_id;
            b.curves = 1;
            return b;
        };
        auto finalize_ctrl = [](RuntimeAnimatorController* c) {
            std::const_pointer_cast<anim::ControllerData>(c->data)->finalize();
        };

        // The wrapper shadows the first bone by name but cannot match the rest
        // of the skeleton. Direct non-bone paths must still target the wrapper hierarchy.
        {
            auto* root = make_go("Controller", nullptr);
            auto* wrapper = make_go("Rig", root->transform())->transform();
            auto* bone = make_go("Rig", wrapper)->transform();
            auto* tip = make_go("Tip", bone)->transform();
            auto* direct = make_go("Extra", root->transform())->transform();
            auto* nested = make_go("Extra", wrapper)->transform();
            auto* avatar = new Avatar();
            avatar->data.skeleton.ids = {0, h("Rig"), h("Rig/Tip")};
            auto data = std::make_shared<anim::ClipData>();
            for (auto path : {"Rig", "Rig/Tip", "Extra"}) {
                auto b = pos_binding(path);
                b.first_curve = data->constants.size();
                data->bindings.push_back(b);
                data->constants.insert(data->constants.end(), {4, 0, 0});
            }
            auto* clip = make_clip("Pose", 1, true, data);
            anim::StateMachine sm;
            sm.states = {state("Base", 0)};
            auto* ctrl = make_ctrl({clip}, {}, {sm}, {anim::Layer{}});
            finalize_ctrl(ctrl);
            auto* a = new Animator();
            root->add_component(a);
            a->set_avatar(avatar);
            a->controller = ctrl;
            auto correct = [&]() {
                return near(wrapper->local_position.x, 0) && near(bone->local_position.x, 4) &&
                       near(tip->local_position.x, 4) && near(direct->local_position.x, 4) &&
                       near(nested->local_position.x, 0);
            };
            anim::update_one(a, 0);
            expect(correct(), "compiled bindings keep a same-named wrapper out of the selected skeleton");
            anim::materialize_path_snapshot(*a->runtime);
            expect(a->runtime->paths.at(h("Rig")) == bone->instance_id &&
                       a->runtime->paths.at(h("Extra")) == direct->instance_id,
                   "late clips see the same bone and non-bone precedence");
            wrapper->local_position = bone->local_position = tip->local_position = direct->local_position = {};
            PlayableDirector director;
            anim::set_timeline_pose(a, director.instance_id, {{{clip->instance_id, 0, 1}}});
            anim::apply_timeline_now(a);
            expect(correct(), "Timeline keeps the selected skeleton together under a same-named wrapper");
            anim::release_timeline(a, director.instance_id);
            player::destroy_immediate(root);
            retire_object(avatar);
            retire_object(ctrl);
            retire_object(clip);
            flush_graveyard();
        }

        // Generic Avatar paths are relative to the model, including extra children
        // and component curves. Layer masks still use the original clip hashes.
        for (int depth : {1, 2}) {
            auto* root = make_go("AnimatorRoot", nullptr);
            auto* decoy = make_go("BoneB", make_go("Decoy", root->transform())->transform())->transform();
            auto* parent = depth == 1 ? root->transform() : make_go("Wrap", root->transform())->transform();
            auto* model = make_go("Model", parent);
            auto* rig = make_go("Rig", model->transform())->transform();
            auto* bone = make_go("BoneA", rig);
            auto* tip = make_go("BoneB", bone->transform())->transform();
            auto* extra = make_go("Extra", model->transform());
            auto* sprite = new render::SpriteRenderer();
            extra->add_component(sprite);
            auto* avatar = new Avatar();
            avatar->data.skeleton.ids = {0, h("Rig"), h("Rig/BoneA"), h("Rig/BoneA/BoneB")};
            avatar->data.motion_index = 1;

            auto pose = [&](float x) {
                auto data = std::make_shared<anim::ClipData>();
                for (auto path : {"Rig/BoneA", "Rig/BoneA/BoneB", "Extra"}) {
                    auto b = pos_binding(path);
                    b.first_curve = data->constants.size();
                    data->bindings.push_back(b);
                    data->constants.insert(data->constants.end(), {x, 0, 0});
                }
                auto color = prop_binding("Extra", 212, "m_Color.a");
                color.first_curve = data->constants.size();
                data->bindings.push_back(color);
                data->constants.push_back(.25f);
                return make_clip("Pose", 1, true, data);
            };
            anim::StateMachine base, upper;
            base.states = {state("Base", 0)};
            upper.states = {state("Upper", 1)};
            anim::Layer mask;
            mask.state_machine = 1;
            mask.skeleton_mask = std::vector<uint32_t>{h("Rig/BoneA")};
            auto* a = new Animator();
            auto* low = pose(3);
            auto* high = pose(9);
            auto* ctrl = make_ctrl({low, high}, {}, {base, upper}, {anim::Layer{}, mask});
            a->controller = ctrl;
            finalize_ctrl(a->controller);
            root->add_component(a);
            anim::update_one(a, 0);
            expect(near(tip->local_position.x, 0), "null avatar ignores nested paths");
            a->set_avatar(avatar);
            anim::update_one(a, 0);
            expect(near(bone->transform()->local_position.x, 9) && near(tip->local_position.x, 3) &&
                       near(decoy->local_position.x, 0), "nested avatar respects masks and ignores decoys");
            expect(near(extra->transform()->local_position.x, 3) && near(sprite->color.a, .25f),
                   "nested model resolves extra transform and component curves");
            auto cache = a->bind_cache;
            player::set_active(root, false);
            step(1, .05f);
            tip->local_position.x = 7;
            player::set_active(root, true);
            anim::update_one(a, 0);
            bool fresh = false;
            for (const auto& slot : a->runtime->slots)
                if (slot.target == tip->instance_id && near(slot.def[0], 7)) fresh = true;
            expect(cache && a->bind_cache == cache && fresh && near(tip->local_position.x, 3),
                   "pooled nested bindings capture fresh defaults on a cache hit");
            player::set_active(root, false);
            step(1, .05f);
            model->name = "Renamed";
            player::set_active(root, true);
            anim::update_one(a, 0);
            expect(cache && a->bind_cache != cache && near(tip->local_position.x, 3),
                   "renaming a wrapper rebuilds nested bindings");
            tip->set_parent(decoy);
            anim::rebind(a);
            tip->local_position = {};
            anim::update_one(a, 0);
            expect(near(tip->local_position.x, 0), "reparented bone loses its model path");
            tip->set_parent(bone->transform());
            bone->name = "Other";
            anim::rebind(a);
            tip->local_position = {};
            anim::update_one(a, 0);
            expect(near(tip->local_position.x, 0), "renamed chain no longer matches");
            bone->name = "BoneA";
            auto* direct = make_go("Extra", root->transform())->transform();
            anim::rebind(a);
            extra->transform()->local_position = {};
            anim::update_one(a, 0);
            expect(near(direct->local_position.x, 3) && near(extra->transform()->local_position.x, 0),
                   "direct paths precede model aliases");
            a->set_avatar(nullptr);
            tip->local_position = {};
            anim::update_one(a, 0);
            expect(near(tip->local_position.x, 0), "clearing the avatar drops nested bindings");
            a->set_avatar(avatar);
            a->keep_state_on_disable = depth == 2;
            anim::update_one(a, 0);
            cache = a->bind_cache;
            player::set_active(root, false);
            step(1, .05f);
            expect(bool(a->runtime) == a->keep_state_on_disable, "sleep respects keep state");
            retire_object(avatar);
            flush_graveyard();
            tip->local_position.x = 8;
            player::set_active(root, true);
            anim::update_one(a, 0);
            expect(cache && a->bind_cache != cache && near(tip->local_position.x, 8),
                   "retiring a sleeping avatar invalidates pooled and retained bindings");
            player::destroy_immediate(root);
            retire_object(ctrl);
            retire_object(low);
            retire_object(high);
            flush_graveyard();
        }

        {
            auto* root = make_go("NestedTracks", nullptr);
            auto* partial = make_go("Partial", root->transform())->transform();
            make_go("Rig", partial);
            auto add_model = [&](const char* name) {
                auto* model = make_go(name, root->transform())->transform();
                auto* rig = make_go("Rig", model)->transform();
                auto* bone = make_go("BoneA", rig)->transform();
                return make_go("BoneB", bone);
            };
            auto* first = add_model("Model");
            auto* second = add_model("Other");
            auto* avatar = new Avatar();
            avatar->data.skeleton.ids = {0, h("Rig"), h("Rig/BoneA"), h("Rig/BoneA/BoneB")};
            auto* a = new Animator();
            root->add_component(a);
            a->set_avatar(avatar);
            auto* tip = first->transform();
            auto data = std::make_shared<anim::ClipData>();
            data->bindings = {pos_binding("Rig/BoneA/BoneB")};
            data->constants = {5, 0, 0};
            auto* clip = make_clip("Nested", 1, true, data);
            PlayableDirector director;
            auto sample = [&]() {
                tip->local_position.x = 0;
                anim::set_timeline_pose(a, director.instance_id, {{{clip->instance_id, 0, 1}}});
                anim::apply_timeline_now(a);
                return tip->local_position.x;
            };
            expect(near(sample(), 5) && near(second->transform()->local_position.x, 0),
                   "Timeline prefers the first complete model over a partial match and a later tie");
            a->set_avatar(nullptr);
            expect(near(sample(), 0), "Timeline drops aliases when the avatar is cleared");
            auto* human = new Avatar();
            human->data.skeleton.ids = avatar->data.skeleton.ids;
            human->data.human.nodes.resize(1);
            human->data.body = {0};
            a->set_avatar(human);
            expect(human->data.is_human() && near(sample(), 0), "Humanoid paths remain root-relative");
            a->set_avatar(avatar);
            expect(near(sample(), 5), "Timeline rebinds an existing clip after avatar assignment");
            retire_object(avatar);
            flush_graveyard();
            expect(near(sample(), 0), "Timeline drops aliases when the avatar retires between frames");
            anim::release_timeline(a, director.instance_id);
            player::destroy_immediate(root);
            retire_object(human);
            retire_object(clip);
            flush_graveyard();
        }

        for (bool material : {false, true}) {
            auto* root = make_go("NestedController", nullptr);
            auto* model = make_go("Model", root->transform())->transform();
            auto* rig = make_go("Rig", model);
            auto* extra = make_go("Extra", model);
            auto* avatar = new Avatar();
            avatar->data.skeleton.ids = {0, h("Rig")};
            auto* a = new Animator();
            root->add_component(a);
            a->set_avatar(avatar);
            auto data = std::make_shared<anim::ClipData>();
            data->bindings = {pos_binding("Rig")};
            data->constants = {4, 0, 0};
            auto* mat = new render::Material();
            auto* sprite = new render::SpriteRenderer();
            rig->add_component(sprite);
            if (material) {
                mat->props.set_float(render::property_id("_Fade"), .1f);
                sprite->push_shared_material(mat);
                auto b = prop_binding("Rig", 212, "_Fade");
                b.custom_type = anim::kCustomRendererMaterial;
                b.attribute = (8u << 28) | (h("_Fade") & 0x0fffffffu);
                b.first_curve = 3;
                data->bindings.push_back(b);
                data->constants.push_back(.6f);
            }
            auto* clip = make_clip("Original", 1, true, data);
            anim::StateMachine sm;
            sm.states = {state("Base", 0)};
            auto* ctrl = make_ctrl({clip}, {}, {sm}, {anim::Layer{}});
            finalize_ctrl(ctrl);
            auto* swap = new RuntimeAnimatorController(ClassID::AnimatorOverrideController);
            swap->base_controller = ctrl;
            a->controller = material ? ctrl : swap;
            anim::update_one(a, 0);
            if (material) {
                auto* block = sprite->property_block_if_any();
                auto* value = block ? block->find(render::property_id("_Fade")) : nullptr;
                expect(a->runtime->compiled_plan->has_material_bindings && !a->bind_cache &&
                           near(rig->transform()->local_position.x, 4) && value && near(value->as_float(), .6f),
                       "uncached material controller binds nested transforms and renderer properties");
            } else {
                auto late = std::make_shared<anim::ClipData>();
                late->bindings = {pos_binding("Extra")};
                late->constants = {7, 0, 0};
                auto* replacement = make_clip("Late", 1, true, late);
                swap->overrides.set_override(clip, replacement);
                anim::update_one(a, 0);
                expect(a->runtime->paths_full && near(extra->transform()->local_position.x, 7),
                       "late override resolves a new nested path from the bind snapshot");
                retire_object(replacement);
            }
            player::destroy_immediate(root);
            retire_object(swap);
            retire_object(ctrl);
            retire_object(clip);
            retire_object(mat);
            retire_object(avatar);
            flush_graveyard();
        }

        // 27a & 27b: AnimatorBindCache hits across SetActive cycles, root reparent, and unrelated renames while
        // refreshing defaults, and invalidates on subtree structural mutations.
        {
            auto d_move = std::make_shared<anim::ClipData>();
            auto b_col_a = prop_binding("part", 212, "m_Color.a");
            b_col_a.first_curve = 3;
            d_move->bindings = {pos_binding("part"), b_col_a};
            d_move->constants = {10.0f, 0.0f, 0.0f, 0.25f};
            auto* c_move = make_clip("bc-move", 1.0f, true, d_move);

            auto d_idle = std::make_shared<anim::ClipData>();
            d_idle->bindings = {prop_binding("part", 212, "m_Color.r")};
            d_idle->constants = {0.5f};
            auto* c_idle = make_clip("bc-idle", 1.0f, true, d_idle);

            anim::StateMachine sm;
            auto s0 = state("Move", 0);
            s0.transitions = {go_to(1, {when("Idle")})};
            sm.states = {s0, state("Idle", 1)};
            auto* bc_ctrl = make_ctrl({c_move, c_idle}, {param("Idle", anim::kParamBool)}, {sm}, {anim::Layer{}});
            finalize_ctrl(bc_ctrl);
            expect(!bc_ctrl->data->needs_hold_tracking, "finalize: single-layer all-wd=true disables hold tracking");

            auto* pool_parent = make_go("pool-parent", nullptr);
            auto* unrelated = make_go("unrelated-orig", nullptr);
            auto* bc_root = make_go("bc-root", nullptr);
            auto* bc_part = make_go("part", bc_root->transform());
            auto* bc_sr = new render::SpriteRenderer();
            bc_sr->color = {1.0f, 1.0f, 1.0f, 0.8f};
            bc_part->add_component(bc_sr);
            auto* bc_anim = new Animator();
            bc_anim->controller = bc_ctrl;
            bc_root->add_component(bc_anim);
            bc_anim->ensure_initialized();

            step(1, 0.05f);
            const void* cache_ptr0 = bc_anim->bind_cache.get();
            expect(cache_ptr0 != nullptr && near(bc_part->transform()->local_position.x, 10.0f) &&
                       near(bc_sr->color.a, 0.25f),
                   "bind_cache: populated on first bind and drives FloatField + Position");

            // Deactivate, reparent root to pool container, rename unrelated object, mutate scene defaults, reactivate:
            // must STILL hit the exact same bind_cache AND capture the fresh scene defaults!
            player::set_active(bc_root, false);
            step(1, 0.05f);
            expect(!bc_anim->runtime && bc_anim->bind_cache.get() == cache_ptr0,
                   "bind_cache: survives pooled SetActive(false) while runtime drops");
            bc_root->transform()->set_parent(pool_parent->transform());
            unrelated->name = "unrelated-renamed";
            bc_part->transform()->local_position.x = 3.5f;
            bc_sr->color.a = 0.9f;
            player::set_active(bc_root, true);
            anim::set_bool(bc_anim, int32_t(h("Idle")), true);
            step(1, 0.05f);
            expect(bc_anim->bind_cache.get() == cache_ptr0,
                   "bind_cache: survives root reparent and unrelated object rename");
            expect(near(bc_part->transform()->local_position.x, 3.5f) && near(bc_sr->color.a, 0.9f) &&
                       near(bc_sr->color.r, 0.5f),
                   "bind_cache: hit captures fresh modified scene defaults for wd=1 slots");

            // Invalidation on direct child rename (CompactName overwrite) and new matching child.
            player::set_active(bc_root, false);
            step(1, 0.05f);
            bc_part->name = "renamed";
            auto* bc_part2 = make_go("part", bc_root->transform());
            auto* bc_sr2 = new render::SpriteRenderer();
            bc_sr2->color.a = 0.7f;
            bc_part2->add_component(bc_sr2);
            player::set_active(bc_root, true);
            step(1, 0.05f);
            const void* cache_ptr1 = bc_anim->bind_cache.get();
            expect(cache_ptr1 != nullptr && cache_ptr1 != cache_ptr0 &&
                       near(bc_part2->transform()->local_position.x, 10.0f) && near(bc_sr2->color.a, 0.25f),
                   "bind_cache: invalidated by child rename and add_child, binds new matching child");

            // Invalidation on direct rename of an empty-named child.
            auto* bc_empty = make_go("", bc_root->transform());
            player::set_active(bc_root, false);
            step(1, 0.05f);
            player::set_active(bc_root, true);
            step(1, 0.05f);
            const void* cache_ptr2 = bc_anim->bind_cache.get();
            player::set_active(bc_root, false);
            step(1, 0.05f);
            bc_empty->name = "later_named";
            player::set_active(bc_root, true);
            step(1, 0.05f);
            const void* cache_ptr3 = bc_anim->bind_cache.get();
            expect(cache_ptr3 != nullptr && cache_ptr3 != cache_ptr2,
                   "bind_cache: invalidated by direct CompactName write on empty-named child");

            // Invalidation on reparenting a child out of the subtree.
            player::set_active(bc_root, false);
            step(1, 0.05f);
            bc_part2->transform()->set_parent(nullptr);
            player::set_active(bc_root, true);
            step(1, 0.05f);
            const void* cache_ptr4 = bc_anim->bind_cache.get();
            expect(cache_ptr4 != nullptr && cache_ptr4 != cache_ptr3,
                   "bind_cache: invalidated when child is reparented");
            bc_part2->transform()->set_parent(bc_root->transform());

            // Invalidation on apply_root_motion toggle and anim::rebind().
            player::set_active(bc_root, false);
            step(1, 0.05f);
            bc_anim->apply_root_motion = true;
            player::set_active(bc_root, true);
            step(1, 0.05f);
            const void* cache_ptr5 = bc_anim->bind_cache.get();
            expect(cache_ptr5 != nullptr && cache_ptr5 != cache_ptr4,
                   "bind_cache: invalidated on apply_root_motion toggle");
            bc_anim->apply_root_motion = false;
            anim::rebind(bc_anim);
            expect(!bc_anim->bind_cache, "bind_cache: anim::rebind() clears cached bind");
            step(1, 0.05f);

            // Invalidation on retiring the controller.
            retire_object(bc_ctrl);
            expect(!bc_anim->bind_cache && bc_anim->controller == nullptr,
                   "bind_cache: retiring controller clears Animator::bind_cache");

            retire_object(bc_anim);
            retire_object(bc_sr2);
            retire_object(bc_part2);
            retire_object(bc_empty);
            retire_object(bc_sr);
            retire_object(bc_part);
            retire_object(bc_root);
            retire_object(unrelated);
            retire_object(pool_parent);
            retire_object(c_idle);
            retire_object(c_move);
            flush_graveyard();
        }

        // 27c: AnimatorOverrideController compiled plan + live override mutation + controller swap.
        {
            auto d0 = std::make_shared<anim::ClipData>();
            d0->bindings = {pos_binding("leaf")};
            d0->constants = {1.0f, 0.0f, 0.0f};
            auto* c0 = make_clip("ov-base", 1.0f, true, d0);

            auto d1 = std::make_shared<anim::ClipData>();
            d1->bindings = {pos_binding("leaf")};
            d1->constants = {2.0f, 0.0f, 0.0f};
            auto* c1 = make_clip("ov-alt1", 1.0f, true, d1);

            auto d2 = std::make_shared<anim::ClipData>();
            d2->bindings = {pos_binding("leaf")};
            d2->constants = {3.0f, 0.0f, 0.0f};
            auto* c2 = make_clip("ov-alt2", 1.0f, true, d2);

            anim::StateMachine sm;
            sm.states = {state("Play", 0)};
            auto* base_ctrl = make_ctrl({c0}, {}, {sm}, {anim::Layer{}});
            finalize_ctrl(base_ctrl);

            auto* ov_ctrl = new RuntimeAnimatorController(ClassID::AnimatorOverrideController);
            ov_ctrl->base_controller = base_ctrl;
            ov_ctrl->overrides = {{c0, c1}};

            auto* ov_root = make_go("ov-root", nullptr);
            auto* ov_leaf = make_go("leaf", ov_root->transform())->transform();
            auto* ov_anim = new Animator();
            ov_anim->controller = ov_ctrl;
            ov_root->add_component(ov_anim);
            ov_anim->ensure_initialized();

            step(1, 0.05f);
            expect(ov_ctrl->binding_plan != nullptr && near(ov_leaf->local_position.x, 2.0f),
                   "override plan: compiles binding plan and plays overridden clip");

            // Live mutation of overrides while Animator stays active must switch immediately.
            ov_ctrl->overrides = {{c0, c2}};
            step(1, 0.05f);
            expect(near(ov_leaf->local_position.x, 3.0f),
                   "override plan: live override mutation switches clip immediately");

            // Swapping controller back to base via set_controller preserves runtime and plays base clip.
            anim::set_controller(ov_anim, base_ctrl);
            step(1, 0.05f);
            expect(near(ov_leaf->local_position.x, 1.0f),
                   "override plan: set_controller back to base plays base clip");

            retire_object(ov_anim);
            retire_object(ov_leaf->game_object);
            retire_object(ov_root);
            retire_object(ov_ctrl);
            retire_object(base_ctrl);
            retire_object(c2);
            retire_object(c1);
            retire_object(c0);
            flush_graveyard();
        }

        // 27d: Single-clip same-(clip, t) cache, external mutation overwrite, PPtr retirement, wd=false hold.
        {
            auto* sp_live = new render::Sprite();
            auto d_clamp = std::make_shared<anim::ClipData>();
            auto b_sp = prop_binding("viz", 212, "m_Sprite");
            b_sp.custom_type = anim::kCustomSpriteRenderer;
            b_sp.is_pptr = true;
            b_sp.first_curve = 0;
            auto b_x = pos_binding("viz");
            b_x.first_curve = 1;
            d_clamp->bindings = {b_sp, b_x};
            d_clamp->constants = {0.0f, 4.0f, 0.0f, 0.0f};
            d_clamp->pptrs.resize(1);
            d_clamp->pptr_ids = {sp_live->instance_id};
            d_clamp->pptr_resolved = {1};
            auto* c_clamp = make_clip("sc-clamp", 0.1f, false, d_clamp);

            auto d_other = std::make_shared<anim::ClipData>();
            d_other->bindings = {prop_binding("viz", 212, "m_Color.g")};
            d_other->constants = {0.2f};
            auto* c_other = make_clip("sc-other", 1.0f, true, d_other);

            anim::StateMachine sm;
            auto st_clamp = state("Clamp", 0);
            st_clamp.write_defaults = true;
            st_clamp.transitions = {go_to(1, {when("NoWD")})};
            auto st_nowd = state("NoWD", 1);
            st_nowd.write_defaults = false;
            sm.states = {st_clamp, st_nowd};
            auto* sc_ctrl = make_ctrl({c_clamp, c_other}, {param("NoWD", anim::kParamBool)}, {sm}, {anim::Layer{}});
            finalize_ctrl(sc_ctrl);
            expect(sc_ctrl->data->needs_hold_tracking, "finalize: state with write_defaults=false enables hold tracking");

            auto* sc_root = make_go("sc-root", nullptr);
            auto* sc_viz = make_go("viz", sc_root->transform());
            auto* sc_sr = new render::SpriteRenderer();
            sc_sr->color = {1.0f, 0.8f, 1.0f, 1.0f};
            sc_viz->add_component(sc_sr);
            auto* sc_anim = new Animator();
            sc_anim->controller = sc_ctrl;
            sc_root->add_component(sc_anim);
            sc_anim->ensure_initialized();

            // Advance past end of non-looping clip so t clamps at 0.1 on every subsequent frame.
            step(3, 0.05f);
            expect(near(sc_viz->transform()->local_position.x, 4.0f) && sc_sr->sprite == sp_live &&
                       near(sc_sr->color.g, 0.8f),
                   "single-clip cache: initial clamped pose writes position, sprite, and default color.g");

            // External script mutates both animated slot and wd=1 slot: same-(clip, t) hit must still overwrite both!
            sc_viz->transform()->set_local_position({99.0f, 0.0f, 0.0f});
            sc_sr->color.g = 0.1f;
            note_anim_target_write(sc_sr, AnimWriteDomain::FloatField);
            step(1, 0.05f);
            expect(near(sc_viz->transform()->local_position.x, 4.0f) && near(sc_sr->color.g, 0.8f),
                   "single-clip cache: same-(clip, t) still overwrites external edits on animated and wd=1 slots");

            // Retiring the Sprite while (clip, t) is unchanged must invalidate cache and clear sprite immediately.
            retire_object(sp_live);
            flush_graveyard();
            step(1, 0.05f);
            expect(sc_sr->sprite == nullptr,
                   "single-clip cache: PPtr retirement invalidates cache and clears SpriteRenderer");

            // Transition to wd=false state: un-animated position.x must NOT reset to default (stays 4.0).
            anim::set_bool(sc_anim, int32_t(h("NoWD")), true);
            step(1, 0.05f);
            expect(near(sc_viz->transform()->local_position.x, 4.0f) && near(sc_sr->color.g, 0.2f),
                   "single-clip cache: write_defaults=false leaves un-animated slots untouched");

            retire_object(sc_anim);
            retire_object(sc_sr);
            retire_object(sc_viz);
            retire_object(sc_root);
            retire_object(sc_ctrl);
            retire_object(c_other);
            retire_object(c_clamp);
            flush_graveyard();
        }

        // 27e: Kind::FloatField direct read/write across CanvasGroup, Camera, and SpriteRenderer.m_Size.
        {
            auto d_ff = std::make_shared<anim::ClipData>();
            auto b_cg = prop_binding("ui", 225, "m_Alpha");
            b_cg.first_curve = 0;
            auto b_cam = prop_binding("cam", 20, "orthographic size");
            b_cam.first_curve = 1;
            auto b_sx = prop_binding("sr", 212, "m_Size.x");
            b_sx.first_curve = 2;
            d_ff->bindings = {b_cg, b_cam, b_sx};
            d_ff->constants = {0.42f, 7.5f, 3.25f};
            auto* c_ff = make_clip("ff-clip", 1.0f, true, d_ff);

            anim::StateMachine sm;
            sm.states = {state("FF", 0)};
            auto* ff_ctrl = make_ctrl({c_ff}, {}, {sm}, {anim::Layer{}});
            finalize_ctrl(ff_ctrl);

            auto* ff_root = make_go("ff-root", nullptr);
            auto* ui_go = make_go("ui", ff_root->transform());
            auto* cg = new render::CanvasGroup();
            cg->alpha = 0.9f;
            ui_go->add_component(cg);
            auto* cam_go = make_go("cam", ff_root->transform());
            auto* cam = new Camera();
            cam->orthographic_size = 5.0f;
            cam_go->add_component(cam);
            auto* sr_go = make_go("sr", ff_root->transform());
            auto* sr_ff = new render::SpriteRenderer();
            sr_ff->size = {1.0f, 2.0f};
            sr_go->add_component(sr_ff);

            auto* ff_anim = new Animator();
            ff_anim->controller = ff_ctrl;
            ff_root->add_component(ff_anim);
            ff_anim->ensure_initialized();

            step(1, 0.05f);
            expect(near(cg->alpha, 0.42f) && near(cam->orthographic_size, 7.5f) && near(sr_ff->size.x, 3.25f),
                   "FloatField: drives CanvasGroup.m_Alpha, Camera.orthographic size, and SpriteRenderer.m_Size.x");
            anim::write_defaults(ff_anim);
            expect(near(cg->alpha, 0.9f) && near(cam->orthographic_size, 5.0f) && near(sr_ff->size.x, 1.0f),
                   "FloatField: write_defaults restores exact pre-bind values");

            retire_object(ff_anim);
            retire_object(sr_ff);
            retire_object(sr_go);
            retire_object(cam);
            retire_object(cam_go);
            retire_object(cg);
            retire_object(ui_go);
            retire_object(ff_root);
            retire_object(ff_ctrl);
            retire_object(c_ff);
            flush_graveyard();
        }
    }

    // 28. Entry-time sampling. A state a script enters (Play, CrossFade) is sampled at its entry time on the update
    //     that applies it, and advances from the next update, as Unity does (measured on Rubinite: a Play()-entered
    //     state reads t = 0 on its entry frame and k * dt after; a CrossFadeInFixedTime destination reads t = 0
    //     while the blend reads dt / duration). A default state entered when the Animator starts is advanced by
    //     its first update (Unity reads t = dt there).
    {
        static GameObject* g_entry_watch = nullptr;
        static std::vector<std::string>* g_entry_log = nullptr;
        static bool g_entry_hook = false;
        if (!g_entry_hook) {
            g_entry_hook = true;
            add_game_object_activity_hook([](GameObject* go) {
                if (g_entry_watch && go == g_entry_watch && g_entry_log)
                    g_entry_log->push_back(go->active_self() ? "GO:ON" : "GO:OFF");
            });
        }
        std::vector<std::string> log;
        g_entry_log = &log;

        // Clip "Swing" (0.4 s): ChildX.x = t (linear), Sound m_IsActive on for [0, 1/60) (Ruby's attack swing), an
        // event at 0 and one at 0.01. Clip "Idle" (1 s, looping) drives nothing.
        auto d_swing = std::make_shared<anim::ClipData>();
        anim::Binding pos;
        pos.path = h("ChildX");
        pos.type_id = 4;
        pos.attribute = anim::kTransformPosition;
        pos.curves = 3;
        pos.first_curve = 0;
        anim::Binding act;
        act.path = h("Sound");
        act.type_id = 1;
        act.attribute = h("m_IsActive");
        act.curves = 1;
        act.first_curve = 3;
        add_streamed_curve(*d_swing, {{0.0f, 0.0f}, {0.4f, 0.4f}}, true);
        add_streamed_curve(*d_swing, {{0.0f, 0.0f}}, false);
        add_streamed_curve(*d_swing, {{0.0f, 0.0f}}, false);
        add_streamed_curve(*d_swing, {{0.0f, 1.0f}, {1.0f / 60.0f, 0.0f}}, false);
        d_swing->bindings = {pos, act};
        for (const auto& ev : std::vector<std::pair<float, const char*>>{{0.0f, "Ev0"}, {0.01f, "Ev10ms"}}) {
            anim::Event e;
            e.time = ev.first;
            e.function = ev.second;
            e.message_options = 1;
            d_swing->events.push_back(e);
        }
        auto* c_swing = make_clip("Swing", 0.4f, false, d_swing);
        auto* c_idle = make_clip("Idle28", 1.0f, true, std::make_shared<anim::ClipData>());
        anim::StateMachine sm;
        sm.states = {state("Idle28", 0), state("Swing", 1)};
        auto* ctrl28 = make_ctrl({c_idle, c_swing}, {}, {sm}, {anim::Layer{}});

        auto* root28 = make_go("entry-root", nullptr);
        auto* child = make_go("ChildX", root28->transform());
        auto* snd = make_go("Sound", root28->transform());
        auto* snd_obs = new render::SpriteRenderer();  // the activity hook reports objects with a component
        snd->add_component(snd_obs);
        player::set_active(snd, false);
        auto* a28 = new Animator();
        a28->controller = ctrl28;
        root28->add_component(a28);
        a28->ensure_initialized();
        g_entry_watch = snd;
        g_log_target = root28;
        auto x = [&] { return child->transform()->local_position.x; };
        auto nt = [&] {
            anim::StateInfo si{};
            anim::state_info(a28, 0, false, &si);
            return si.normalized_time;
        };

        // 28a: the default state's first update advances it (Unity reads t = dt there).
        step(1, 0.02f);
        expect(current_state(a28) == h("Idle28") && near(nt(), 0.02f), "entry 28a: the default state's first update samples dt");

        // 28b: Play() samples t = 0 on its entry frame, then dt, 2 dt: every curve, events at the entry time once,
        // the one-frame activation pulse at t = 0 on the entry frame (OnEnable) and off on the next.
        log.clear();
        g_event_log.clear();
        anim::set_event_observer_for_test([](GameObject* go, const anim::Event& e) {
            on_event(go, e);
            if (g_entry_log && g_log_target && go == g_log_target) g_entry_log->push_back("EV:" + e.function);
        });
        anim::play(a28, int32_t(h("Swing")), 0, 0.0f, false);
        step(1, 0.05f);
        const float x0 = x(), nt0 = nt();
        const bool on0 = snd->active_self();
        const std::vector<std::string> log0 = log;
        step(1, 0.05f);
        const float x1 = x();
        const bool on1 = snd->active_self();
        step(1, 0.05f);
        const float x2 = x();
        anim::set_event_observer_for_test(on_event);
        expect(near(x0, 0.0f) && nt0 == 0.0f && near(x1, 0.05f) && near(x2, 0.1f),
               "entry 28b: Play() samples t = 0 on the entry frame, then dt and 2 dt");
        expect(on0 && !on1 && log0.size() == 2 && log0[0] == "GO:ON" && log0[1] == "EV:Ev0",
               "entry 28b: the t = 0 activation pulse and the t = 0 event play on the entry frame");
        expect(log.size() == 4 && log[2] == "GO:OFF" && log[3] == "EV:Ev10ms",
               "entry 28b: the next frame turns the pulse off and fires the 10 ms event, nothing fires twice");

        // 28c: Play() with a normalized time samples that time on the entry frame.
        anim::play(a28, int32_t(h("Swing")), 0, 0.5f, false);
        step(1, 0.05f);
        const float xh0 = x();
        step(1, 0.05f);
        expect(near(xh0, 0.2f) && near(x(), 0.25f), "entry 28c: Play(state, 0, 0.5) samples 0.5 on the entry frame");

        // 28d: Animator.Update(0) right after Play applies it at the entry time; the next update advances by dt.
        anim::play(a28, int32_t(h("Swing")), 0, 0.0f, false);
        anim::update_one(a28, 0.0f);
        const float xu0 = x();
        step(1, 0.05f);
        expect(near(xu0, 0.0f) && near(x(), 0.05f), "entry 28d: Update(0) after Play samples 0, the next update dt");

        // 28e: CrossFadeInFixedTime: the destination reads its offset on the first frame while the blend advances.
        anim::play(a28, int32_t(h("Idle28")), 0, 0.0f, false);
        step(2, 0.05f);
        anim::cross_fade(a28, int32_t(h("Swing")), 0.2f, 0, 0.0f, 0.0f, true);
        step(1, 0.02f);
        anim::StateInfo nx{};
        anim::TransitionInfo ti{};
        const bool in_t = anim::state_info(a28, 0, true, &nx) && anim::transition_info(a28, 0, &ti);
        const float xc0 = x();
        step(1, 0.02f);
        anim::StateInfo nx1{};
        anim::state_info(a28, 0, true, &nx1);
        expect(in_t && nx.normalized_time == 0.0f && near(ti.normalized_time, 0.1f) && near(xc0, 0.0f) &&
                   near(nx1.normalized_time, 0.02f / 0.4f),
               "entry 28e: CrossFadeInFixedTime's destination reads t = 0 on the first frame, the blend dt / duration");

        // 28f: two Plays before one update: the last wins and is sampled at its own time.
        anim::play(a28, int32_t(h("Swing")), 0, 0.0f, false);
        anim::play(a28, int32_t(h("Swing")), 0, 0.25f, false);
        step(1, 0.05f);
        const float xp0 = x();
        step(1, 0.05f);
        expect(near(xp0, 0.1f) && near(x(), 0.15f), "entry 28f: the last Play before an update wins and is sampled at its time");

        g_entry_watch = nullptr;
        g_entry_log = nullptr;
        g_log_target = nullptr;
        retire_object(a28);
        retire_object(snd_obs);
        retire_object(snd);
        retire_object(child);
        retire_object(root28);
        retire_object(ctrl28);
        retire_object(c_swing);
        retire_object(c_idle);
        flush_graveyard();

        // 28g: root motion: a Play()-entered state moves nothing on its entry frame, then its curve's delta.
        {
            auto md = std::make_shared<anim::ClipData>();
            anim::Binding rb;
            rb.path = 0;
            rb.attribute = anim::kTransformPosition;
            rb.type_id = 4;
            rb.curves = 3;
            rb.first_curve = 0;
            md->bindings.push_back(rb);
            add_streamed_curve(*md, {{0.0f, 0.0f}, {1.0f, 2.0f}}, true);
            add_streamed_curve(*md, {{0.0f, 0.0f}}, false);
            add_streamed_curve(*md, {{0.0f, 0.0f}}, false);
            md->has_root_curve = true;
            md->root_binding = 0;
            AnimationClip* walk = make_clip("Walk28", 1.0f, true, md);
            AnimationClip* stand = make_clip("Stand28", 1.0f, true, std::make_shared<anim::ClipData>());
            anim::StateMachine rsm;
            rsm.states = {state("Stand28", 0), state("Walk28", 1)};
            auto* rctrl = make_ctrl({stand, walk}, {}, {rsm}, {anim::Layer{}});
            Animator* ra = make_animator("entry-root-motion", rctrl);
            ra->apply_root_motion = true;
            step(1, 0.1f);
            anim::play(ra, int32_t(h("Walk28")), 0, 0.0f, false);
            step(1, 0.1f);
            const float rx0 = ra->game_object->transform()->position().x;
            step(1, 0.1f);
            expect(near(rx0, 0.0f) && near(ra->game_object->transform()->position().x, 0.2f),
                   "entry 28g: root motion is 0 on a Play()-entered state's entry frame, then the curve's delta");
            retire_object(ra);
            retire_object(rctrl);
            retire_object(walk);
            retire_object(stand);
            flush_graveyard();
        }
    }

    // 29. A disabled Animator a script steps by hand (Animator.Update with keepAnimatorStateOnDisable, as reduced-rate
    //     updaters do) keeps its binding and its state across the frame's passes: no rebind on each manual step.
    {
        auto data = std::make_shared<anim::ClipData>();
        anim::Binding b;
        b.path = h("child");
        b.type_id = 4;
        b.attribute = anim::kTransformPosition;
        b.curves = 3;
        data->bindings = {b};
        data->constants = {3, 0, 0};
        auto* clip = make_clip("manual29", 1, true, data);
        anim::StateMachine machine;
        machine.states = {state("Loop29", 0)};
        auto* ctrl29 = make_ctrl({clip}, {}, {machine}, {anim::Layer{}});
        for (int keep = 0; keep < 2; keep++) {
            auto* a29 = make_animator("manual", ctrl29);
            auto* original = make_go("child", a29->game_object->transform())->transform();
            a29->keep_state_on_disable = keep != 0;
            a29->enabled = false;
            anim::behaviour_enabled_changed(a29);
            anim::update_one(a29, 0.1f);
            const size_t indexed = anim::active_animator_index_size();
            // Swap the bound child for a same-named one: only a rebind would find the new one.
            original->game_object->name = "renamed";
            auto* replacement = make_go("child", a29->game_object->transform())->transform();
            for (int i = 0; i < 3; i++) {
                step(1, 0.1f);
                anim::update_one(a29, 0.1f);
            }
            anim::StateInfo info{};
            anim::state_info(a29, 0, false, &info);
            expect(near(original->local_position.x, 3) && near(replacement->local_position.x, 0),
                   keep ? "manual 29: a kept-state disabled Animator stepped by hand keeps its binding"
                        : "manual 29: a disabled Animator stepped by hand keeps its binding");
            expect(near(info.normalized_time, 0.4f), "manual 29: its state advances across the manual steps");
            expect(anim::active_animator_index_size() == indexed, "manual 29: it stays out of the frame's pass");
            retire_object(replacement->game_object);
            retire_object(original->game_object);
            retire_object(a29->game_object);
            retire_object(a29);
            flush_graveyard();
        }
        // 29b. Disabled and enabled again with keepAnimatorStateOnDisable (an idle Animator put to sleep and woken):
        //      the binding stays while the hierarchy under it is the same, and is made again when it changed.
        for (int restructure = 0; restructure < 2; restructure++) {
            auto* a29 = make_animator("sleeper", ctrl29);
            auto* original = make_go("child", a29->game_object->transform())->transform();
            a29->keep_state_on_disable = true;
            step(2, 0.1f);
            a29->enabled = false;
            anim::behaviour_enabled_changed(a29);
            step(1, 0.1f);
            Transform* replacement = nullptr;
            if (restructure) {
                original->game_object->name = "renamed";
                original->bump_subtree_structure();
                replacement = make_go("child", a29->game_object->transform())->transform();
            }
            a29->enabled = true;
            anim::behaviour_enabled_changed(a29);
            original->local_position = {0, 0, 0};
            step(1, 0.1f);
            anim::StateInfo info{};
            anim::state_info(a29, 0, false, &info);
            if (!restructure) {
                expect(near(original->local_position.x, 3), "sleep 29b: woken with the same hierarchy, the binding stays");
            } else {
                expect(near(replacement->local_position.x, 3) && near(original->local_position.x, 0),
                       "sleep 29b: woken after the hierarchy changed, it binds again");
            }
            expect(near(info.normalized_time, 0.3f), "sleep 29b: the kept state goes on from where it stopped");
            if (replacement) retire_object(replacement->game_object);
            retire_object(original->game_object);
            retire_object(a29->game_object);
            retire_object(a29);
            flush_graveyard();
        }
        // 29b2..29b6. Speculative Timeline prebinding lifecycle and slot-exact default retention.
        {
            auto make_pos_clip = [&](const char* name, const char* path, float x) {
                auto d = std::make_shared<anim::ClipData>();
                anim::Binding b;
                b.path = h(path);
                b.type_id = 4;
                b.attribute = anim::kTransformPosition;
                b.curves = 3;
                d->bindings = {b};
                d->constants = {x, 0, 0};
                return make_clip(name, 1.0f, true, d);
            };
            AnimationClip* tl_empty_clip = make_clip("tl_empty_29b", 1.0f, true, std::make_shared<anim::ClipData>());
            AnimationClip* tl_other_clip = make_pos_clip("tl_other_29b", "unrelated_prop", -4.0f);
            AnimationClip* tl_child_clip = make_pos_clip("tl_child_29b", "sleeper_prebind/child", -5.0f);
            AnimationClip* tl_fresh_child_clip = make_pos_clip("tl_fchild_29b", "fresh_play_prebind/child", -5.0f);

            // 29b2. Speculative prebind on a sleeping kept Animator inside a Timeline subtree writing a
            //       bound target must preserve pending hierarchy revalidation across disable, continuous
            //       enable, and Play() before first resumed evaluation.
            for (int mode = 0; mode < 4; mode++) {
                auto* tl_a = make_animator("sleeper_prebind_tl", nullptr);
                auto* tl_dir = new PlayableDirector();
                tl_a->game_object->add_component(tl_dir);
                auto* a29 = make_animator("sleeper_prebind", ctrl29);
                a29->game_object->transform()->set_parent(tl_a->game_object->transform(), false);
                auto* original = make_go("child", a29->game_object->transform())->transform();
                a29->keep_state_on_disable = true;
                step(2, 0.1f);
                a29->enabled = false;
                anim::behaviour_enabled_changed(a29);
                step(1, 0.1f);
                a29->enabled = true;
                anim::behaviour_enabled_changed(a29);
                if (mode == 3) anim::play(a29, 0, 0, 0.0f, false);
                anim::set_timeline_pose(tl_a, tl_dir->instance_id,
                                        {{anim::TimelineSample{tl_child_clip->instance_id, 0.0f, 1.0f}}});
                anim::apply_timeline_now(tl_a);
                if (mode == 0) {
                    a29->enabled = false;
                    anim::behaviour_enabled_changed(a29);
                } else if (mode == 1) {
                    a29->game_object->set_active_self(false);
                }
                original->game_object->name = "renamed";
                original->bump_subtree_structure();
                Transform* replacement = make_go("child", a29->game_object->transform())->transform();
                if (mode == 0) {
                    a29->enabled = true;
                    anim::behaviour_enabled_changed(a29);
                } else if (mode == 1) {
                    a29->game_object->set_active_self(true);
                }
                original->local_position = {0, 0, 0};
                step(1, 0.1f);
                expect(near(replacement->local_position.x, 3) && near(original->local_position.x, 0),
                       mode == 0   ? "sleep 29b2: kept Animator revalidates after speculative prebind + component disable"
                       : mode == 1 ? "sleep 29b2: kept Animator revalidates after speculative prebind + GO deactivate"
                       : mode == 2 ? "sleep 29b2: kept Animator revalidates while continuously enabled after prebind"
                                   : "sleep 29b2: kept Animator revalidates after Play() + speculative prebind");
                anim::release_timeline(tl_a, tl_dir->instance_id);
                retire_object(replacement->game_object);
                retire_object(original->game_object);
                retire_object(a29->game_object);
                retire_object(a29);
                retire_object(tl_dir);
                retire_object(tl_a->game_object);
                retire_object(tl_a);
                flush_graveyard();
            }

            // 29b3. Manual apply_timeline_now() that does NOT write a fresh Animator's property (outside
            //       subtree, or inside subtree with an empty clip, or inside subtree writing a different
            //       property) must NOT capture a stale default through first evaluation + write_defaults().
            for (int variant = 0; variant < 3; variant++) {
                auto* tl_a = make_animator("no_overlap_tl", nullptr);
                auto* tl_dir = new PlayableDirector();
                tl_a->game_object->add_component(tl_dir);
                auto* other = make_go("unrelated_prop", tl_a->game_object->transform())->transform();
                auto* a29 = make_animator("fresh_no_overlap", ctrl29);
                if (variant > 0) a29->game_object->transform()->set_parent(tl_a->game_object->transform(), false);
                auto* child = make_go("child", a29->game_object->transform())->transform();
                child->local_position = {1.0f, 0, 0};
                anim::play(a29, 0, 0, 0.0f, false);
                AnimationClip* clip = (variant == 1) ? tl_empty_clip : tl_other_clip;
                anim::set_timeline_pose(tl_a, tl_dir->instance_id,
                                        {{anim::TimelineSample{clip->instance_id, 0.0f, 1.0f}}});
                anim::apply_timeline_now(tl_a);
                child->local_position = {9.0f, 0, 0};
                step(1, 0.1f);
                expect(near(child->local_position.x, 3.0f),
                       "sleep 29b3: first evaluation after non-overlapping Timeline animates to 3");
                anim::write_defaults(a29);
                expect(near(child->local_position.x, 9.0f),
                       variant == 0   ? "sleep 29b3: outside Timeline does not pin stale default"
                       : variant == 1 ? "sleep 29b3: ancestor empty-clip Timeline does not pin stale default"
                                      : "sleep 29b3: ancestor non-overlapping Timeline does not pin stale default");
                anim::release_timeline(tl_a, tl_dir->instance_id);
                retire_object(child->game_object);
                retire_object(a29->game_object);
                retire_object(a29);
                retire_object(other->game_object);
                retire_object(tl_dir);
                retire_object(tl_a->game_object);
                retire_object(tl_a);
                flush_graveyard();
            }

            // 29b4. Fresh Animator inside a Timeline subtree whose property IS written by apply_timeline_now():
            //       (a) untouched slots still capture subsequent script edits through first evaluation, while
            //           the Timeline-written slot retains its pre-Timeline default;
            //       (b) disable / rebind / set_controller(nullptr) before evaluation never clobbers script edits.
            {
                auto d_two = std::make_shared<anim::ClipData>();
                anim::Binding b0, b1;
                b0.path = h("child");
                b0.type_id = 4;
                b0.attribute = anim::kTransformPosition;
                b0.curves = 3;
                b0.first_curve = 0;
                b1.path = h("other");
                b1.type_id = 4;
                b1.attribute = anim::kTransformPosition;
                b1.curves = 3;
                b1.first_curve = 3;
                d_two->bindings = {b0, b1};
                d_two->constants = {3, 0, 0, 4, 0, 0};
                AnimationClip* clip_two = make_clip("two_29b4", 1.0f, true, d_two);
                anim::StateMachine m_two;
                m_two.states = {state("LoopTwo", 0)};
                auto* ctrl_two = make_ctrl({clip_two}, {}, {m_two}, {anim::Layer{}});
                auto* tl_a = make_animator("partial_tl", nullptr);
                auto* tl_dir = new PlayableDirector();
                tl_a->game_object->add_component(tl_dir);
                auto* a29 = make_animator("fresh_play_prebind", ctrl_two);
                a29->game_object->transform()->set_parent(tl_a->game_object->transform(), false);
                auto* child = make_go("child", a29->game_object->transform())->transform();
                auto* other = make_go("other", a29->game_object->transform())->transform();
                child->local_position = {1.0f, 0, 0};
                other->local_position = {2.0f, 0, 0};
                anim::set_timeline_pose(tl_a, tl_dir->instance_id,
                                        {{anim::TimelineSample{tl_fresh_child_clip->instance_id, 0.0f, 1.0f}}});
                anim::apply_timeline_now(tl_a);
                expect(near(child->local_position.x, -5.0f), "sleep 29b4a: Timeline overwrote child.x to -5");
                other->local_position = {9.0f, 0, 0};
                step(1, 0.1f);
                anim::write_defaults(a29);
                expect(near(child->local_position.x, 1.0f) && near(other->local_position.x, 9.0f),
                       "sleep 29b4a: Timeline-written slot keeps pre-Timeline default 1 while untouched slot captures script edit 9");
                anim::release_timeline(tl_a, tl_dir->instance_id);
                retire_object(other->game_object);
                retire_object(child->game_object);
                retire_object(a29->game_object);
                retire_object(a29);
                retire_object(tl_dir);
                retire_object(tl_a->game_object);
                retire_object(tl_a);
                retire_object(ctrl_two);
                retire_object(clip_two);
                flush_graveyard();
            }
            for (int op = 0; op < 3; op++) {
                auto* tl_a = make_animator("fresh_play_prebind_tl", nullptr);
                auto* tl_dir = new PlayableDirector();
                tl_a->game_object->add_component(tl_dir);
                auto* a29 = make_animator("fresh_play_prebind", ctrl29);
                a29->game_object->transform()->set_parent(tl_a->game_object->transform(), false);
                auto* child = make_go("child", a29->game_object->transform())->transform();
                child->local_position = {1.0f, 0, 0};
                a29->write_defaults_on_disable = true;
                a29->keep_state_on_disable = true;
                anim::play(a29, 0, 0, 0.0f, false);
                anim::set_timeline_pose(tl_a, tl_dir->instance_id,
                                        {{anim::TimelineSample{tl_fresh_child_clip->instance_id, 0.0f, 1.0f}}});
                anim::apply_timeline_now(tl_a);
                child->local_position = {9.0f, 0, 0};
                if (op == 0) {
                    a29->enabled = false;
                    anim::behaviour_enabled_changed(a29);
                    step(1, 0.1f);
                } else if (op == 1) {
                    anim::rebind(a29);
                } else {
                    anim::set_controller(a29, nullptr);
                }
                expect(near(child->local_position.x, 9.0f),
                       op == 0   ? "sleep 29b4b: Play() + ancestor prebind + disable before evaluate does not clobber"
                       : op == 1 ? "sleep 29b4b: Play() + ancestor prebind + rebind before evaluate does not clobber"
                                 : "sleep 29b4b: Play() + ancestor prebind + set_controller(null) before evaluate does not clobber");
                anim::release_timeline(tl_a, tl_dir->instance_id);
                retire_object(child->game_object);
                retire_object(a29->game_object);
                retire_object(a29);
                retire_object(tl_dir);
                retire_object(tl_a->game_object);
                retire_object(tl_a);
                flush_graveyard();
            }

            // 29b5. Timeline gap (empty layers writing cached slot defaults): a newly enabled descendant
            //       Animator captures its pre-gap scene value (7) before the gap restores the Timeline's
            //       cached default (1).
            {
                auto* tl_a = make_animator("gap_prebind_tl", nullptr);
                auto* tl_dir = new PlayableDirector();
                tl_a->game_object->add_component(tl_dir);
                auto* a29 = make_animator("fresh_play_prebind", ctrl29);
                a29->game_object->transform()->set_parent(tl_a->game_object->transform(), false);
                auto* child = make_go("child", a29->game_object->transform())->transform();
                a29->enabled = false;
                anim::behaviour_enabled_changed(a29);
                child->local_position = {1.0f, 0, 0};
                // First evaluate binds Timeline slot default = 1 and writes -5.
                anim::set_timeline_pose(tl_a, tl_dir->instance_id,
                                        {{anim::TimelineSample{tl_fresh_child_clip->instance_id, 0.0f, 1.0f}}});
                anim::apply_timeline_now(tl_a);
                // Script sets child.x = 7 and enables descendant Animator right before a Timeline gap.
                child->local_position = {7.0f, 0, 0};
                a29->enabled = true;
                anim::behaviour_enabled_changed(a29);
                anim::set_timeline_pose(tl_a, tl_dir->instance_id, {});
                anim::apply_timeline_now(tl_a);
                expect(near(child->local_position.x, 1.0f), "sleep 29b5: Timeline gap wrote cached default 1");
                step(1, 0.1f);
                anim::write_defaults(a29);
                expect(near(child->local_position.x, 7.0f),
                       "sleep 29b5: descendant captured pre-gap scene value 7 before Timeline gap wrote 1");
                anim::release_timeline(tl_a, tl_dir->instance_id);
                retire_object(child->game_object);
                retire_object(a29->game_object);
                retire_object(a29);
                retire_object(tl_dir);
                retire_object(tl_a->game_object);
                retire_object(tl_a);
                flush_graveyard();
            }

            // 29b6a. Kept Animator waking with a new hierarchy child + Play() + ancestor apply_timeline_now()
            //        must not speculatively bind/overwrite untouched new slots on disable / rebind / set_controller.
            {
                auto d_two = std::make_shared<anim::ClipData>();
                anim::Binding b0, b1;
                b0.path = h("child");
                b0.type_id = 4;
                b0.attribute = anim::kTransformPosition;
                b0.curves = 3;
                b0.first_curve = 0;
                b1.path = h("other");
                b1.type_id = 4;
                b1.attribute = anim::kTransformPosition;
                b1.curves = 3;
                b1.first_curve = 3;
                d_two->bindings = {b0, b1};
                d_two->constants = {3, 0, 0, 4, 0, 0};
                AnimationClip* clip_two = make_clip("two_29b6", 1.0f, true, d_two);
                anim::StateMachine m_two;
                m_two.states = {state("LoopTwo6", 0)};
                auto* ctrl_two = make_ctrl({clip_two}, {}, {m_two}, {anim::Layer{}});
                for (int op = 0; op < 3; op++) {
                    auto* tl_a = make_animator("kept_partial_tl", nullptr);
                    auto* tl_dir = new PlayableDirector();
                    tl_a->game_object->add_component(tl_dir);
                    auto* a29 = make_animator("fresh_play_prebind", ctrl_two);
                    a29->game_object->transform()->set_parent(tl_a->game_object->transform(), false);
                    auto* child = make_go("child", a29->game_object->transform())->transform();
                    child->local_position = {1.0f, 0, 0};
                    a29->keep_state_on_disable = true;
                    a29->write_defaults_on_disable = true;
                    step(1, 0.1f);
                    a29->enabled = false;
                    anim::behaviour_enabled_changed(a29);
                    step(1, 0.1f);
                    // Add a new untouched child while asleep, then wake + Play() + ancestor apply_timeline_now().
                    auto* other = make_go("other", a29->game_object->transform())->transform();
                    other->local_position = {2.0f, 0, 0};
                    a29->enabled = true;
                    anim::behaviour_enabled_changed(a29);
                    anim::play(a29, 0, 0, 0.0f, false);
                    anim::set_timeline_pose(tl_a, tl_dir->instance_id,
                                            {{anim::TimelineSample{tl_fresh_child_clip->instance_id, 0.0f, 1.0f}}});
                    anim::apply_timeline_now(tl_a);
                    other->local_position = {9.0f, 0, 0};
                    if (op == 0) {
                        a29->enabled = false;
                        anim::behaviour_enabled_changed(a29);
                        step(1, 0.1f);
                    } else if (op == 1) {
                        anim::rebind(a29);
                    } else {
                        anim::set_controller(a29, nullptr);
                    }
                    expect(near(other->local_position.x, 9.0f),
                           op == 0   ? "sleep 29b6a: kept Animator disable does not overwrite untouched new slot"
                           : op == 1 ? "sleep 29b6a: kept Animator rebind does not overwrite untouched new slot"
                                     : "sleep 29b6a: kept Animator set_controller does not overwrite untouched new slot");
                    anim::release_timeline(tl_a, tl_dir->instance_id);
                    retire_object(other->game_object);
                    retire_object(child->game_object);
                    retire_object(a29->game_object);
                    retire_object(a29);
                    retire_object(tl_dir);
                    retire_object(tl_a->game_object);
                    retire_object(tl_a);
                    flush_graveyard();
                }
                retire_object(ctrl_two);
                retire_object(clip_two);
                flush_graveyard();
            }

            // 29b6b. Temporarily reparenting a kept Animator's child away during an ancestor manual
            //        Timeline evaluation and restoring it before resumed evaluation preserves its original
            //        kept default (no speculative rebind_kept() discarding the temporarily missing slot).
            {
                auto* tl_a = make_animator("kept_reparent_tl", nullptr);
                auto* tl_dir = new PlayableDirector();
                tl_a->game_object->add_component(tl_dir);
                auto* other = make_go("unrelated_prop", tl_a->game_object->transform())->transform();
                auto* a29 = make_animator("kept_reparent", ctrl29);
                a29->game_object->transform()->set_parent(tl_a->game_object->transform(), false);
                auto* child = make_go("child", a29->game_object->transform())->transform();
                auto* tmp_parent = make_go("tmp_parent", nullptr)->transform();
                child->local_position = {1.0f, 0, 0};
                a29->keep_state_on_disable = true;
                step(1, 0.1f);
                expect(near(child->local_position.x, 3.0f), "sleep 29b6b: initial evaluation moves child to 3");
                a29->enabled = false;
                anim::behaviour_enabled_changed(a29);
                step(1, 0.1f);
                // Temporarily reparent child away while awake + manual Timeline evaluation runs, then restore.
                child->set_parent(tmp_parent, false);
                child->local_position = {8.0f, 0, 0};
                a29->enabled = true;
                anim::behaviour_enabled_changed(a29);
                anim::set_timeline_pose(tl_a, tl_dir->instance_id,
                                        {{anim::TimelineSample{tl_other_clip->instance_id, 0.0f, 1.0f}}});
                anim::apply_timeline_now(tl_a);
                child->set_parent(a29->game_object->transform(), false);
                step(1, 0.1f);
                anim::write_defaults(a29);
                expect(near(child->local_position.x, 1.0f),
                       "sleep 29b6b: temporarily reparented child keeps original default 1 across manual Timeline eval");
                anim::release_timeline(tl_a, tl_dir->instance_id);
                retire_object(tmp_parent->game_object);
                retire_object(child->game_object);
                retire_object(a29->game_object);
                retire_object(a29);
                retire_object(other->game_object);
                retire_object(tl_dir);
                retire_object(tl_a->game_object);
                retire_object(tl_a);
                flush_graveyard();
            }

            // 29b6c. Waking kept Normal Animator whose newly added child is overwritten by either a manual
            //        OR scheduled Timeline on its wake frame must capture the pre-Timeline default (1), not (-5).
            for (int scheduled = 0; scheduled < 2; scheduled++) {
                auto* tl_a = make_animator("kept_wake_tl", nullptr);
                auto* tl_dir = new PlayableDirector();
                tl_a->game_object->add_component(tl_dir);
                auto* a29 = make_animator("fresh_play_prebind", ctrl29);
                a29->game_object->transform()->set_parent(tl_a->game_object->transform(), false);
                a29->keep_state_on_disable = true;
                // Initial evaluation before "child" exists, then sleep.
                step(1, 0.1f);
                a29->enabled = false;
                anim::behaviour_enabled_changed(a29);
                step(1, 0.1f);
                // Add "child" while asleep at x = 1, then wake with ancestor Timeline writing x = -5.
                auto* child = make_go("child", a29->game_object->transform())->transform();
                child->local_position = {1.0f, 0, 0};
                a29->enabled = true;
                anim::behaviour_enabled_changed(a29);
                anim::set_timeline_pose(tl_a, tl_dir->instance_id,
                                        {{anim::TimelineSample{tl_fresh_child_clip->instance_id, 0.0f, 1.0f}}});
                if (!scheduled) anim::apply_timeline_now(tl_a);
                step(1, 0.1f);
                expect(near(child->local_position.x, 3.0f),
                       scheduled ? "sleep 29b6c: waking kept Animator animates new child to 3 (scheduled TL)"
                                 : "sleep 29b6c: waking kept Animator animates new child to 3 (manual TL)");
                anim::write_defaults(a29);
                expect(near(child->local_position.x, 1.0f),
                       scheduled ? "sleep 29b6c: waking kept Animator restores pre-Timeline default 1 (scheduled TL)"
                                 : "sleep 29b6c: waking kept Animator restores pre-Timeline default 1 (manual TL)");
                anim::release_timeline(tl_a, tl_dir->instance_id);
                retire_object(child->game_object);
                retire_object(a29->game_object);
                retire_object(a29);
                retire_object(tl_dir);
                retire_object(tl_a->game_object);
                retire_object(tl_a);
                flush_graveyard();
            }

            // 29b6d. Waking kept Animator whose override controller changes while sleeping (discarding its
            //        old bound plan while retaining the same "child" position property) must snapshot the
            //        pre-Timeline scene pose (3) before an ancestor Timeline writes (-5), not restore (-5).
            {
                AnimationClip* ov_clip = make_pos_clip("ov_pos_29b6d", "child", 6.0f);
                auto* ov = new RuntimeAnimatorController(ClassID::AnimatorOverrideController);
                ov->base_controller = ctrl29;
                ov->overrides = {{clip, ov_clip}};
                for (int scheduled = 0; scheduled < 2; scheduled++) {
                    auto* tl_a = make_animator("kept_ov_tl", nullptr);
                    auto* tl_dir = new PlayableDirector();
                    tl_a->game_object->add_component(tl_dir);
                    auto* a29 = make_animator("fresh_play_prebind", ctrl29);
                    a29->game_object->transform()->set_parent(tl_a->game_object->transform(), false);
                    auto* child = make_go("child", a29->game_object->transform())->transform();
                    a29->keep_state_on_disable = true;
                    step(2, 0.1f);
                    expect(near(child->local_position.x, 3.0f), "sleep 29b6d: initial pose at 3");
                    a29->enabled = false;
                    anim::behaviour_enabled_changed(a29);
                    step(1, 0.1f);
                    // Switch to override (different compiled plan, same child position binding) while sleeping.
                    anim::set_controller(a29, ov);
                    a29->enabled = true;
                    anim::behaviour_enabled_changed(a29);
                    anim::set_timeline_pose(tl_a, tl_dir->instance_id,
                                            {{anim::TimelineSample{tl_fresh_child_clip->instance_id, 0.0f, 1.0f}}});
                    if (!scheduled) anim::apply_timeline_now(tl_a);
                    step(1, 0.1f);
                    expect(near(child->local_position.x, 6.0f),
                           scheduled ? "sleep 29b6d: override animates child to 6 (scheduled TL)"
                                     : "sleep 29b6d: override animates child to 6 (manual TL)");
                    anim::write_defaults(a29);
                    expect(near(child->local_position.x, 3.0f),
                           scheduled ? "sleep 29b6d: override wake restores pre-Timeline pose 3 (scheduled TL)"
                                     : "sleep 29b6d: override wake restores pre-Timeline pose 3 (manual TL)");
                    anim::release_timeline(tl_a, tl_dir->instance_id);
                    retire_object(child->game_object);
                    retire_object(a29->game_object);
                    retire_object(a29);
                    retire_object(tl_dir);
                    retire_object(tl_a->game_object);
                    retire_object(tl_a);
                    flush_graveyard();
                }
                retire_object(ov);
                retire_object(ov_clip);
                flush_graveyard();
            }

            retire_object(tl_fresh_child_clip);
            retire_object(tl_child_clip);
            retire_object(tl_other_clip);
            retire_object(tl_empty_clip);
            flush_graveyard();
        }
        // 29c. An override switched while it sleeps: woken, it binds to the new override's curves. The old one's scale
        //      curve leaves no slot behind to write its default over the script's scale.
        {
            auto curve = [](const char* name, uint32_t attr, float v) {
                auto d = std::make_shared<anim::ClipData>();
                anim::Binding b;
                b.path = h("child");
                b.type_id = 4;
                b.attribute = attr;
                b.curves = 3;
                d->bindings = {b};
                d->constants = {v, v, v};
                return make_clip(name, 1, true, d);
            };
            AnimationClip* base_clip = curve("base29c", anim::kTransformPosition, 1);
            AnimationClip* scale_clip = curve("scale29c", anim::kTransformScale, 2);
            AnimationClip* pos_clip = curve("pos29c", anim::kTransformPosition, 3);
            anim::StateMachine m;
            m.states = {state("Loop29c", 0)};
            auto* base = make_ctrl({base_clip}, {}, {m}, {anim::Layer{}});
            auto make_ov = [&](AnimationClip* to) {
                auto* ov = new RuntimeAnimatorController(ClassID::AnimatorOverrideController);
                ov->base_controller = base;
                ov->overrides = {{base_clip, to}};
                return ov;
            };
            auto* ov_scale = make_ov(scale_clip);
            auto* ov_pos = make_ov(pos_clip);
            auto* a29 = make_animator("override sleeper", ov_scale);
            auto* child = make_go("child", a29->game_object->transform())->transform();
            a29->keep_state_on_disable = true;
            step(2, 0.1f);
            const bool scaled = near(child->local_scale.x, 2);
            a29->enabled = false;
            anim::behaviour_enabled_changed(a29);
            step(1, 0.1f);
            anim::set_controller(a29, ov_pos);
            a29->enabled = true;
            anim::behaviour_enabled_changed(a29);
            step(1, 0.1f);
            child->local_scale = {5, 5, 5};
            step(1, 0.1f);
            anim::StateInfo info{};
            anim::state_info(a29, 0, false, &info);
            expect(scaled && near(child->local_position.x, 3) && near(child->local_scale.x, 5),
                   "sleep 29c: an override switched while asleep is bound on waking, with no stale slot left");
            expect(near(info.normalized_time, 0.4f), "sleep 29c: the state machine keeps its progress");
            retire_object(child->game_object);
            retire_object(a29->game_object);
            retire_object(a29);
            retire_object(ov_scale);
            retire_object(ov_pos);
            retire_object(base);
            retire_object(base_clip);
            retire_object(scale_clip);
            retire_object(pos_clip);
            flush_graveyard();
        }

        // 29d. A material curve that found no property binds again on waking: the renderer got a material with the
        //      property while the Animator slept, which doesn't change the hierarchy's version.
        {
            const int32_t fade_id = render::property_id("_Fade");
            auto* plain = new render::Material();
            auto* fading = new render::Material();
            fading->props.set_float(fade_id, 1.0f);
            auto d = std::make_shared<anim::ClipData>();
            anim::Binding b;
            b.path = h("fx");
            b.attribute = (8u << 28) | (h("_Fade") & 0x0fffffffu);
            b.type_id = int32_t(ClassID::SpriteRenderer);
            b.custom_type = anim::kCustomRendererMaterial;
            d->bindings = {b};
            d->constants = {0.35f};
            AnimationClip* mclip = make_clip("fade29d", 1, true, d);
            anim::StateMachine m;
            m.states = {state("Fade29d", 0)};
            auto* mctrl = make_ctrl({mclip}, {}, {m}, {anim::Layer{}});
            auto* a29 = make_animator("material sleeper", mctrl);
            auto* sr = new render::SpriteRenderer();
            sr->push_shared_material(plain);
            GameObject* fx = make_go("fx", a29->game_object->transform());
            fx->add_component(sr);
            a29->keep_state_on_disable = true;
            step(1, 0.1f);
            const bool unbound = sr->property_block_if_any() == nullptr;
            a29->enabled = false;
            anim::behaviour_enabled_changed(a29);
            step(1, 0.1f);
            sr->set_shared_material(0, fading);
            a29->enabled = true;
            anim::behaviour_enabled_changed(a29);
            step(1, 0.1f);
            const render::PropertySheet* pb = sr->property_block_if_any();
            const render::PropValue* pv = pb ? pb->find(fade_id) : nullptr;
            expect(unbound && pv && near(pv->as_float(), 0.35f),
                   "sleep 29d: a material curve unbound before the sleep binds to the new material on waking");
            // The next sleep re-resolves the same property. The live block contains our own
            // animated fade, while WriteDefaultValues must still recover the original 1.0.
            a29->enabled = false;
            anim::behaviour_enabled_changed(a29);
            step(1, 0.1f);
            a29->enabled = true;
            anim::behaviour_enabled_changed(a29);
            step(1, 0.1f);
            anim::write_defaults(a29);
            pb = sr->property_block_if_any();
            pv = pb ? pb->find(fade_id) : nullptr;
            expect(pv && near(pv->as_float(), 1.0f), "sleep 29d: a kept material curve restores its original default");
            retire_object(sr);
            retire_object(fx);
            retire_object(a29->game_object);
            retire_object(a29);
            retire_object(mctrl);
            retire_object(mclip);
            retire_object(plain);
            retire_object(fading);
            flush_graveyard();
        }

        retire_object(ctrl29);
        retire_object(clip);
        flush_graveyard();
    }

    // 30. Unchanged-write skipping (RADICAL_ANIM_SKIP_UNCHANGED): whole-Animator O(1) skip on held frames,
    //     per-slot skip on advancing frames, immediate restoration after external writes across all 8 domains,
    //     unshared isolation, multi-Animator conflict safety, non-skippable pass-through, retire invalidation,
    //     write_defaults=false interleaving, and A/B parity with RADICAL_ANIM_SKIP_UNCHANGED=0.
    {
        auto prop_binding = [&](const char* path, int32_t type_id, const char* attr) {
            anim::Binding b;
            b.path = path && *path ? h(path) : 0;
            b.attribute = h(attr);
            b.type_id = type_id;
            b.curves = 1;
            return b;
        };
        auto finalize_ctrl = [](RuntimeAnimatorController* c) {
            std::const_pointer_cast<anim::ControllerData>(c->data)->finalize();
        };

        auto* sp_a = new render::Sprite();
        auto* sp_b = new render::Sprite();

        // Build a controller with 2 states:
        // - Held (wd=true, non-looping 0.1s): clamps at t=0.1 and drives Active, Position, Rotation, Scale,
        //   BehaviourEnabled, RendererEnabled, FloatField (color.a, CanvasGroup.alpha), Sprite, Collider2D.size.x.
        // - Moving (wd=true, looping 1.0s): linearly animates Position.x while keeping Active and color.a constant,
        //   and leaving Collider2D.size.x unanimated (WriteDefaults restores it).
        // - NoWD (wd=false, non-looping 0.1s): animates only Position.x so Active is left alone.
        auto d_held = std::make_shared<anim::ClipData>();
        {
            anim::Binding b_act;
            b_act.path = h("sub");
            b_act.type_id = 1;
            b_act.attribute = h("m_IsActive");
            b_act.first_curve = 0;

            anim::Binding b_pos;
            b_pos.path = h("sub");
            b_pos.type_id = 4;
            b_pos.attribute = anim::kTransformPosition;
            b_pos.curves = 3;
            b_pos.first_curve = 1;

            anim::Binding b_rot;
            b_rot.path = h("sub");
            b_rot.type_id = 4;
            b_rot.attribute = anim::kTransformRotation;
            b_rot.curves = 4;
            b_rot.first_curve = 4;

            anim::Binding b_scl;
            b_scl.path = h("sub");
            b_scl.type_id = 4;
            b_scl.attribute = anim::kTransformScale;
            b_scl.curves = 3;
            b_scl.first_curve = 8;

            anim::Binding b_ben = prop_binding("sub", int32_t(ClassID::BoxCollider2D), "m_Enabled");
            b_ben.first_curve = 11;

            anim::Binding b_ren = prop_binding("sub", int32_t(ClassID::SpriteRenderer), "m_Enabled");
            b_ren.first_curve = 12;

            anim::Binding b_col = prop_binding("sub", int32_t(ClassID::SpriteRenderer), "m_Color.a");
            b_col.first_curve = 13;

            anim::Binding b_size = prop_binding("sub", int32_t(ClassID::SpriteRenderer), "m_Size.x");
            b_size.first_curve = 14;

            anim::Binding b_spr;
            b_spr.path = h("sub");
            b_spr.type_id = int32_t(ClassID::SpriteRenderer);
            b_spr.custom_type = anim::kCustomSpriteRenderer;
            b_spr.is_pptr = true;
            b_spr.first_curve = 15;

            anim::Binding b_c2d = prop_binding("sub", int32_t(ClassID::BoxCollider2D), "m_Size.x");
            b_c2d.first_curve = 16;

            anim::Binding b_flip = prop_binding("sub", int32_t(ClassID::SpriteRenderer), "m_FlipX");
            b_flip.first_curve = 17;

            d_held->bindings = {b_act, b_pos, b_rot, b_scl, b_ben, b_ren, b_col, b_size, b_spr, b_c2d, b_flip};
            d_held->constants = {
                1.0f,                    // Active = true
                5.0f,  6.0f, 7.0f,       // Position
                0.0f,  0.0f, 0.0f, 1.0f, // Rotation
                2.0f,  3.0f, 4.0f,       // Scale
                1.0f,                    // BoxCollider2D.enabled = true
                1.0f,                    // SpriteRenderer.enabled = true
                0.75f,                   // SpriteRenderer.color.a
                2.5f,                    // SpriteRenderer.size.x
                0.0f,                    // pptr index 0 -> sp_a
                3.5f,                    // BoxCollider2D.size.x
                1.0f,                    // SpriteRenderer.flip_x = true (RenderProp)
            };
            d_held->pptrs.resize(1);
            d_held->pptr_ids = {sp_a->instance_id};
            d_held->pptr_resolved = {1};
        }
        auto* c_held = make_clip("skip30-held", 0.1f, false, d_held);

        auto d_move = std::make_shared<anim::ClipData>();
        {
            add_streamed_curve(*d_move, {{0.0f, 1.0f}, {1.0f, 11.0f}}, true);  // pos.x
            add_streamed_curve(*d_move, {{0.0f, 0.0f}, {1.0f, 0.0f}}, false);  // pos.y
            add_streamed_curve(*d_move, {{0.0f, 0.0f}, {1.0f, 0.0f}}, false);  // pos.z
            anim::Binding b_pos;
            b_pos.path = h("sub");
            b_pos.type_id = 4;
            b_pos.attribute = anim::kTransformPosition;
            b_pos.curves = 3;
            b_pos.first_curve = 0;

            anim::Binding b_act;
            b_act.path = h("sub");
            b_act.type_id = 1;
            b_act.attribute = h("m_IsActive");
            b_act.first_curve = 3;

            anim::Binding b_col = prop_binding("sub", int32_t(ClassID::SpriteRenderer), "m_Color.a");
            b_col.first_curve = 4;

            d_move->bindings = {b_pos, b_act, b_col};
            d_move->constants = {1.0f, 0.75f};
        }
        auto* c_move = make_clip("skip30-move", 1.0f, true, d_move);

        auto d_nowd = std::make_shared<anim::ClipData>();
        {
            anim::Binding b_pos;
            b_pos.path = h("sub");
            b_pos.type_id = 4;
            b_pos.attribute = anim::kTransformPosition;
            b_pos.curves = 3;
            b_pos.first_curve = 0;
            d_nowd->bindings = {b_pos};
            d_nowd->constants = {9.0f, 0.0f, 0.0f};
        }
        auto* c_nowd = make_clip("skip30-nowd", 0.1f, false, d_nowd);

        anim::State st_held = state("Held", 0);
        anim::State st_move = state("Moving", 1);
        anim::State st_nowd = state("NoWD", 2);
        st_nowd.write_defaults = false;
        anim::StateMachine sm30;
        sm30.states = {st_held, st_move, st_nowd};
        auto* ctrl30 = make_ctrl({c_held, c_move, c_nowd}, {}, {sm30}, {anim::Layer{}});
        finalize_ctrl(ctrl30);

        auto* root30 = make_go("skip30-root", nullptr);
        auto* sub30 = make_go("sub", root30->transform());
        auto* sr30 = new render::SpriteRenderer();
        sr30->color = {1.0f, 1.0f, 1.0f, 1.0f};
        sub30->add_component(sr30);
        auto* cg30 = new render::CanvasGroup();
        cg30->alpha = 1.0f;
        sub30->add_component(cg30);
        auto* box30 = new physics2d::Collider2D(ClassID::BoxCollider2D);
        box30->size = {1.0f, 1.0f};
        sub30->add_component(box30);
        auto* a30 = new Animator();
        a30->controller = ctrl30;
        root30->add_component(a30);
        a30->ensure_initialized();

        // 30a. Held single-clip frame takes whole-Animator O(1) skip (0 slot_written).
        anim::set_skip_unchanged_for_test(1);
        anim::update_one(a30, 0.2f);  // clamps at t=0.1, writes all 11 slots cleanly
        anim::update_one(a30, 0.2f);  // settles same_single_pose
        anim::reset_skip_write_stats();
        anim::update_one(a30, 0.05f);
        {
            const anim::SkipWriteStats st = anim::skip_write_stats();
            expect(st.whole_skipped_animators == 1 && st.whole_skipped_slots == 11 && st.slot_written == 0,
                   "skip30a: held single-clip frame skips all 11 skippable slots in O(1)");
        }

        // 30b. External write to EACH of the 8 domains immediately restores the animated value on next tick.
        player::set_active(sub30, false);
        anim::update_one(a30, 0.05f);
        expect(sub30->active_self() == true, "skip30b: external SetActive restored immediately");

        sub30->transform()->set_local_position({99.0f, 88.0f, 77.0f});
        anim::update_one(a30, 0.05f);
        expect(near(sub30->transform()->local_position.x, 5.0f) && near(sub30->transform()->local_position.y, 6.0f),
               "skip30b: external Transform position restored immediately");

        sub30->transform()->local_rotation = anim::euler_degrees({0.0f, 0.0f, 45.0f});
        sub30->transform()->mark_transform_changed();
        anim::update_one(a30, 0.05f);
        expect(near(sub30->transform()->local_rotation.w, 1.0f),
               "skip30b: external Transform rotation restored immediately");

        sub30->transform()->local_scale = {9.0f, 9.0f, 9.0f};
        sub30->transform()->mark_transform_changed();
        anim::update_one(a30, 0.05f);
        expect(near(sub30->transform()->local_scale.x, 2.0f),
               "skip30b: external Transform scale restored immediately");

        player::set_behaviour_enabled(box30, false);
        anim::update_one(a30, 0.05f);
        expect(box30->enabled == true, "skip30b: external Behaviour.enabled restored immediately");

        render::set_renderer_enabled(sr30, false);
        anim::update_one(a30, 0.05f);
        expect(sr30->enabled == true, "skip30b: external Renderer.enabled restored immediately");

        sr30->color.a = 0.1f;
        sr30->size.x = 0.2f;
        note_anim_target_write(sr30, AnimWriteDomain::FloatField);
        anim::update_one(a30, 0.05f);
        expect(near(sr30->color.a, 0.75f) && near(sr30->size.x, 2.5f),
               "skip30b: external FloatField writes restored immediately");

        sr30->sprite = sp_b;
        note_anim_target_write(sr30, AnimWriteDomain::Sprite);
        anim::update_one(a30, 0.05f);
        expect(sr30->sprite == sp_a, "skip30b: external SpriteRenderer.sprite restored immediately");

        box30->size.x = 12.0f;
        physics2d::collider_changed(box30);
        anim::update_one(a30, 0.05f);
        expect(near(box30->size.x, 3.5f), "skip30b: external Collider2D property restored immediately");

        sr30->flip_x = false;
        note_anim_target_write(sr30, AnimWriteDomain::RenderProp);
        anim::update_one(a30, 0.05f);
        expect(sr30->flip_x == true, "skip30b: external RenderProp property restored immediately");

        // 30c. Mutating UN-ANIMATED sibling objects does NOT invalidate skipping on a30.
        auto* uninit_go = make_go("unanimated-sibling", nullptr);
        auto* uninit_sr = new render::SpriteRenderer();
        uninit_go->add_component(uninit_sr);
        anim::update_one(a30, 0.05f);  // settle after box30 restore
        anim::reset_skip_write_stats();
        player::set_active(uninit_go, false);
        uninit_go->transform()->set_local_position({42.0f, 0.0f, 0.0f});
        render::set_renderer_enabled(uninit_sr, false);
        uninit_sr->color.a = 0.123f;
        note_anim_target_write(uninit_sr, AnimWriteDomain::FloatField);
        anim::update_one(a30, 0.05f);
        {
            const anim::SkipWriteStats st = anim::skip_write_stats();
            expect(st.whole_skipped_animators == 1 && st.slot_written == 0,
                   "skip30c: writes to un-animated objects never break skipping");
        }

        // 30d. Advancing clip (per-slot skip): Moving animates Position.x every frame, while unchanged
        //      animated slots (Active, color.a) and unanimated WriteDefaults slots (Rotation, Scale,
        //      BehaviourEnabled, RendererEnabled, CanvasGroup.alpha, Sprite, Collider2D) are skipped!
        anim::play(a30, int32_t(h("Moving")), 0, 0.0f, false);
        anim::update_one(a30, 0.1f);  // first frame of Moving (sets up clean baseline for all 11 slots)
        anim::update_one(a30, 0.1f);  // second frame: Position moves, all other 10 slots unchanged
        anim::reset_skip_write_stats();
        anim::update_one(a30, 0.1f);
        {
            const anim::SkipWriteStats st = anim::skip_write_stats();
            expect(st.whole_skipped_animators == 0 && st.slot_skipped == 10 && st.slot_written == 1 &&
                       near(sub30->transform()->local_position.x, 3.0f),
                   "skip30d: advancing clip writes only changing Position slot and skips 10 unchanged/WD slots");
        }

        // 30e. Unshared isolation: another Animator mutating its OWN Transform does NOT invalidate a30.
        auto* root30_other = make_go("skip30-other", nullptr);
        auto* sub30_other = make_go("sub", root30_other->transform());
        auto* a30_other = new Animator();
        a30_other->controller = ctrl30;
        root30_other->add_component(a30_other);
        a30_other->ensure_initialized();
        anim::play(a30, int32_t(h("Held")), 0, 0.0f, false);
        anim::update_one(a30, 0.2f);  // entry frame (t=0)
        anim::update_one(a30, 0.2f);  // advances and clamps at t=0.1, writes clean baseline
        anim::play(a30_other, int32_t(h("Moving")), 0, 0.0f, false);
        anim::update_one(a30_other, 0.1f);
        anim::reset_skip_write_stats();
        anim::update_one(a30_other, 0.1f);  // mutates sub30_other's unshared Transform
        anim::update_one(a30, 0.05f);       // a30 clamps at t=0.1 again -> must whole-skip!
        {
            const anim::SkipWriteStats st = anim::skip_write_stats();
            expect(st.whole_skipped_animators == 1,
                   "skip30e: another Animator mutating its own unshared target does not break skipping");
        }

        // 30f. Two Animators binding the SAME GameObject / Transform / SpriteRenderer with different values:
        //      second Animator wins every frame, and when second is disabled first IMMEDIATELY restores its value!
        {
            auto make_const_ctrl = [&](const char* nm, float active_v, float pos_x, float alpha_v) {
                auto cd = std::make_shared<anim::ClipData>();
                anim::Binding ba;
                ba.path = h("shared");
                ba.type_id = 1;
                ba.attribute = h("m_IsActive");
                ba.first_curve = 0;
                anim::Binding bp;
                bp.path = h("shared");
                bp.type_id = 4;
                bp.attribute = anim::kTransformPosition;
                bp.curves = 3;
                bp.first_curve = 1;
                anim::Binding bc = prop_binding("shared", int32_t(ClassID::SpriteRenderer), "m_Color.a");
                bc.first_curve = 4;
                cd->bindings = {ba, bp, bc};
                cd->constants = {active_v, pos_x, 0.0f, 0.0f, alpha_v};
                auto* cl = make_clip(nm, 0.1f, false, cd);
                anim::StateMachine sm;
                sm.states = {state("S", 0)};
                auto* c = make_ctrl({cl}, {}, {sm}, {anim::Layer{}});
                finalize_ctrl(c);
                return std::pair{c, cl};
            };
            auto [ctrl_a, clip_a] = make_const_ctrl("conflict-a", 1.0f, 10.0f, 0.25f);
            auto [ctrl_b, clip_b] = make_const_ctrl("conflict-b", 0.0f, 20.0f, 0.85f);
            auto* sh_root = make_go("conflict-root", nullptr);
            auto* sh_child = make_go("shared", sh_root->transform());
            auto* sh_sr = new render::SpriteRenderer();
            sh_child->add_component(sh_sr);
            auto* anim_a = new Animator();
            anim_a->controller = ctrl_a;
            sh_root->add_component(anim_a);
            auto* anim_b = new Animator();
            anim_b->controller = ctrl_b;
            sh_root->add_component(anim_b);
            anim_a->ensure_initialized();
            anim_b->ensure_initialized();

            // Run 3 frames with both active: anim_b (later creation) must win every frame, and anim_a must NOT skip.
            bool order_ok = true;
            for (int f = 0; f < 3; f++) {
                anim::update_one(anim_a, 0.1f);
                order_ok = order_ok && sh_child->active_self() == true &&
                           near(sh_child->transform()->local_position.x, 10.0f) && near(sh_sr->color.a, 0.25f);
                anim::update_one(anim_b, 0.1f);
                order_ok = order_ok && sh_child->active_self() == false &&
                           near(sh_child->transform()->local_position.x, 20.0f) && near(sh_sr->color.a, 0.85f);
            }
            expect(order_ok && sh_child->anim_shared && sh_child->transform()->anim_shared && sh_sr->anim_shared,
                   "skip30f: two Animators on the same target never skip each other and keep Unity order");

            // Disable anim_b: anim_a immediately restores its values on the very next tick!
            anim::update_one(anim_a, 0.1f);
            expect(sh_child->active_self() == true && near(sh_child->transform()->local_position.x, 10.0f) &&
                       near(sh_sr->color.a, 0.25f),
                   "skip30f: once second Animator stops, first restores all shared properties immediately");

            retire_object(anim_b);
            retire_object(anim_a);
            retire_object(sh_sr);
            retire_object(sh_child);
            retire_object(sh_root);
            retire_object(ctrl_b);
            retire_object(ctrl_a);
            retire_object(clip_b);
            retire_object(clip_a);
            flush_graveyard();
        }

        // 30g. Non-skippable slots (e.g. a domain-less pure Registered property, or a non-pure Registered whose
        //      setter mutates a later skippable slot in the same Animator) are NEVER skipped!
        {
            static GameObject* side_effect_go = nullptr;
            static float custom_field = 0.0f;
            static float pure_custom_field = 0.0f;
            custom_field = 0.0f;
            pure_custom_field = 0.0f;
            anim::register_float_property(
                212, "m_SkipTestPureNonDom", +[](Component*) { return pure_custom_field; },
                +[](Component*, float v) { pure_custom_field = v; }, true);
            anim::register_float_property(
                212, "m_SkipTestNonPure", +[](Component*) { return custom_field; },
                +[](Component*, float v) {
                    custom_field = v;
                    if (side_effect_go) player::set_active(side_effect_go, false);
                },
                false);

            auto cd = std::make_shared<anim::ClipData>();
            anim::Binding b_pnd = prop_binding("ns", int32_t(ClassID::SpriteRenderer), "m_SkipTestPureNonDom");
            b_pnd.first_curve = 0;
            anim::Binding b_act;
            b_act.path = h("ns");
            b_act.type_id = 1;
            b_act.attribute = h("m_IsActive");
            b_act.first_curve = 1;
            cd->bindings = {b_pnd, b_act};
            cd->constants = {1.0f, 1.0f};
            auto* cl = make_clip("skip30g-pure-ns", 0.1f, false, cd);
            anim::StateMachine sm;
            sm.states = {state("S", 0)};
            auto* c = make_ctrl({cl}, {}, {sm}, {anim::Layer{}});
            finalize_ctrl(c);

            auto* ns_root = make_go("skip30g-root", nullptr);
            auto* ns_child = make_go("ns", ns_root->transform());
            auto* ns_sr = new render::SpriteRenderer();
            ns_child->add_component(ns_sr);
            auto* ns_anim = new Animator();
            ns_anim->controller = c;
            ns_root->add_component(ns_anim);
            ns_anim->ensure_initialized();

            anim::update_one(ns_anim, 0.2f);
            anim::update_one(ns_anim, 0.05f);
            // Mutate non-skippable pure_custom_field directly in memory without any epoch bump: must still be
            // overwritten even while the skippable Active slot is whole-skipped!
            pure_custom_field = 0.0f;
            anim::reset_skip_write_stats();
            anim::update_one(ns_anim, 0.05f);
            {
                const anim::SkipWriteStats st = anim::skip_write_stats();
                expect(near(pure_custom_field, 1.0f) && st.whole_skipped_animators == 1 && st.whole_skipped_slots == 1 &&
                           st.slot_written == 1,
                       "skip30g: whole-skip still executes non-skippable slots while skipping skippable ones");
            }

            // Non-pure Registered slot before Active slot: whole-skip disabled and same-frame mutation restored!
            auto cd2 = std::make_shared<anim::ClipData>();
            anim::Binding b_np = prop_binding("ns", int32_t(ClassID::SpriteRenderer), "m_SkipTestNonPure");
            b_np.first_curve = 0;
            cd2->bindings = {b_np, b_act};
            cd2->constants = {1.0f, 1.0f};
            auto* cl2 = make_clip("skip30g-nonpure", 0.1f, false, cd2);
            anim::StateMachine sm2;
            sm2.states = {state("S", 0)};
            auto* c2 = make_ctrl({cl2}, {}, {sm2}, {anim::Layer{}});
            finalize_ctrl(c2);
            anim::set_controller(ns_anim, c2);
            side_effect_go = ns_child;
            anim::update_one(ns_anim, 0.2f);
            custom_field = 0.0f;  // force non-pure setter to run on held frame and deactivate ns_child
            anim::update_one(ns_anim, 0.05f);
            expect(ns_child->active_self() == true && near(custom_field, 1.0f),
                   "skip30g: non-pure Registered setter side effect on later skippable slot is restored same frame");
            side_effect_go = nullptr;

            retire_object(ns_anim);
            retire_object(ns_sr);
            retire_object(ns_child);
            retire_object(ns_root);
            retire_object(c2);
            retire_object(c);
            retire_object(cl2);
            retire_object(cl);
            flush_graveyard();
        }

        // 30h. write_defaults=false interleaving: external SetActive while slot is skipped by base_wd==0
        //      must NOT be forgotten when returning to write_defaults=true!
        anim::play(a30, int32_t(h("Held")), 0, 0.0f, false);
        anim::update_one(a30, 0.2f);
        expect(sub30->active_self() == true, "skip30h: Held activates sub30");
        player::set_active(sub30, false);  // external edit before entering NoWD
        anim::play(a30, int32_t(h("NoWD")), 0, 0.0f, false);
        anim::update_one(a30, 0.2f);  // NoWD leaves Active alone, but MUST clear Active slot's stale wrote_valid!
        expect(sub30->active_self() == false, "skip30h: NoWD leaves external inactive state alone");
        anim::play(a30, int32_t(h("Held")), 0, 0.0f, false);
        anim::update_one(a30, 0.2f);  // returning to Held must NOT falsely skip Active!
        expect(sub30->active_self() == true,
               "skip30h: returning from write_defaults=false restores externally changed Active slot");

        // 30i. Target retirement invalidates skip cleanly (retiring sp_a clears sr30->sprite).
        anim::update_one(a30, 0.05f);  // settle Held with sp_a
        retire_object(sp_a);
        flush_graveyard();
        anim::update_one(a30, 0.05f);
        expect(sr30->sprite == nullptr, "skip30i: retiring animated Sprite asset invalidates skip cleanly");

        // 30j. RADICAL_ANIM_SKIP_UNCHANGED=0 vs =1 produces bit-for-bit identical values with 0 skips when off.
        auto run_ab = [&](int mode) {
            anim::set_skip_unchanged_for_test(mode);
            anim::reset_skip_write_stats();
            anim::play(a30, int32_t(h("Moving")), 0, 0.0f, false);
            for (int f = 0; f < 5; f++) anim::update_one(a30, 0.1f);
            anim::play(a30, int32_t(h("Held")), 0, 0.0f, false);
            for (int f = 0; f < 3; f++) anim::update_one(a30, 0.1f);
            return std::tuple{sub30->active_self(), sub30->transform()->local_position, sr30->color.a, cg30->alpha,
                              box30->size.x, anim::skip_write_stats()};
        };
        auto [act0, pos0, ca0, ga0, bx0, st0] = run_ab(0);
        auto [act1, pos1, ca1, ga1, bx1, st1] = run_ab(1);
        anim::set_skip_unchanged_for_test(-1);
        expect(act0 == act1 && pos0.x == pos1.x && pos0.y == pos1.y && pos0.z == pos1.z && ca0 == ca1 &&
                   ga0 == ga1 && bx0 == bx1 && st0.whole_skipped_animators == 0 && st0.slot_skipped == 0 &&
                   st1.whole_skipped_animators > 0 && st1.slot_skipped > 0,
               "skip30j: RADICAL_ANIM_SKIP_UNCHANGED=0 matches =1 bit-for-bit (0 skips off, skips active on)");

        // 30k. Quaternion (custom_type=0) and Euler (custom_type=4 / custom_type=14) Transform rotation bindings
        //      on the same Transform must collapse into a single Rotation slot so Write Defaults from an inactive
        //      Euler clip never overwrites an active Quaternion clip's rotation (and vice versa), and transitions
        //      between them blend cleanly. Also verifies RADICAL_ANIM_SKIP_UNCHANGED=0 matches =1 bit-for-bit.
        for (uint8_t euler_custom : {uint8_t(4), uint8_t(14)}) {
            auto d_q = std::make_shared<anim::ClipData>();
            anim::Binding bq;
            bq.path = h("joint");
            bq.type_id = 4;
            bq.attribute = anim::kTransformRotation;
            bq.custom_type = 0;
            bq.curves = 4;
            d_q->bindings = {bq};
            d_q->constants = {0.0f, 0.0f, 0.0f, 1.0f};
            auto* cl_q = make_clip("skip30k-quat", 0.4f, true, d_q);

            auto d_e = std::make_shared<anim::ClipData>();
            anim::Binding be;
            be.path = h("joint");
            be.type_id = 4;
            be.attribute = anim::kTransformEuler;
            be.custom_type = euler_custom;
            be.curves = 3;
            d_e->bindings = {be};
            d_e->constants = {0.0f, 0.0f, 45.0f};
            auto* cl_e = make_clip("skip30k-euler", 0.4f, true, d_e);

            auto d_r = std::make_shared<anim::ClipData>();
            auto* cl_r = make_clip("skip30k-rest", 0.4f, true, d_r);

            anim::StateMachine smk;
            anim::State st_q = state("Q", 0);
            anim::State st_e = state("E", 1);
            anim::State st_r = state("R", 2);
            anim::Transition tr_qe = go_to(1, {when("ToE")}, 0.2f);
            tr_qe.fixed_duration = true;
            st_q.transitions.push_back(tr_qe);
            smk.states = {st_q, st_e, st_r};
            auto* ctrlk = make_ctrl({cl_q, cl_e, cl_r}, {param("ToE", anim::kParamBool)}, {smk}, {anim::Layer{}});
            finalize_ctrl(ctrlk);

            auto run_unified = [&](int mode) {
                anim::set_skip_unchanged_for_test(mode);
                auto* rk = make_go("skip30k-root", nullptr);
                auto* jk = make_go("joint", rk->transform());
                jk->transform()->local_rotation = anim::euler_degrees({0.0f, 0.0f, 90.0f});
                auto* ak = new Animator();
                ak->controller = ctrlk;
                rk->add_component(ak);
                ak->ensure_initialized();
                anim::update_one(ak, 0.1f);  // Q drives identity (must not be clobbered to 90 deg by E's WriteDefaults)
                anim::update_one(ak, 0.05f);
                const Quaternion q_id = jk->transform()->local_rotation;
                anim::set_bool(ak, int32_t(h("ToE")), true);
                anim::update_one(ak, 0.1f);  // transition starts (progress 0.0)
                anim::update_one(ak, 0.1f);  // mid-transition Q (0 deg) -> E (45 deg) at progress 0.5 (~22.5 deg)
                const Quaternion q_mid = jk->transform()->local_rotation;
                anim::update_one(ak, 0.15f);  // transition complete: E drives 45 deg
                const Quaternion q_e = jk->transform()->local_rotation;
                anim::play(ak, int32_t(h("R")), 0, 0.0f, false);
                anim::update_one(ak, 0.1f);  // R has no rotation curve: WriteDefaults restores 90 deg rest
                const Quaternion q_rest = jk->transform()->local_rotation;
                retire_object(ak);
                retire_object(jk);
                retire_object(rk);
                flush_graveyard();
                return std::array<Quaternion, 4>{q_id, q_mid, q_e, q_rest};
            };
            const auto a = run_unified(0);
            const auto b = run_unified(1);
            anim::set_skip_unchanged_for_test(-1);
            const Quaternion exp_id{0.0f, 0.0f, 0.0f, 1.0f};
            const Quaternion exp_mid = anim::euler_degrees({0.0f, 0.0f, 22.5f});
            const Quaternion exp_e = anim::euler_degrees({0.0f, 0.0f, 45.0f});
            const Quaternion exp_rest = anim::euler_degrees({0.0f, 0.0f, 90.0f});
            auto quat_close = [](const Quaternion& u, const Quaternion& v) {
                return std::fabs(u.x * v.x + u.y * v.y + u.z * v.z + u.w * v.w) > 0.9995f;
            };
            expect(quat_close(a[0], exp_id) && quat_close(a[1], exp_mid) && quat_close(a[2], exp_e) &&
                       quat_close(a[3], exp_rest),
                   "skip30k: quat (custom_type=0) and Euler (custom_type=4/14) share one Rotation slot across play, blend, and WriteDefaults");
            bool same = true;
            for (size_t i = 0; i < 4; i++)
                same = same && near(a[i].x, b[i].x) && near(a[i].y, b[i].y) && near(a[i].z, b[i].z) &&
                       near(a[i].w, b[i].w);
            expect(same, "skip30k: unified Rotation slot matches RADICAL_ANIM_SKIP_UNCHANGED=0 vs =1 bit-for-bit");

            retire_object(ctrlk);
            retire_object(cl_r);
            retire_object(cl_e);
            retire_object(cl_q);
            flush_graveyard();
        }

        retire_object(a30_other);
        retire_object(sub30_other);
        retire_object(root30_other);
        retire_object(uninit_sr);
        retire_object(uninit_go);
        retire_object(a30);
        retire_object(box30);
        retire_object(cg30);
        retire_object(sr30);
        retire_object(sub30);
        retire_object(root30);
        retire_object(ctrl30);
        retire_object(c_nowd);
        retire_object(c_move);
        retire_object(c_held);
        retire_object(sp_b);
        flush_graveyard();
    }

    // 31. Zero-allocation UTF-16 CRC32 and SpanUtf8 parity (Animator.StringToHash, LayerMask.NameToLayer, tags).
    {
        auto check_utf16_case = [&](const char* label, const std::vector<uint16_t>& u16) {
            managed::ManagedSpanWrapper span{u16.empty() ? nullptr : const_cast<uint16_t*>(u16.data()),
                                             int32_t(u16.size())};
            const std::string ref_utf8 = managed::to_utf8(&span);
            const uint32_t ref_crc = anim::crc32(ref_utf8);
            const uint32_t got_crc = anim::crc32_utf16(u16.empty() ? nullptr : u16.data(), u16.size());
            const managed::SpanUtf8 view(&span);
            expect(got_crc == ref_crc && view.view() == ref_utf8, label);
        };
        auto ascii_u16 = [](const char* s) {
            std::vector<uint16_t> out;
            for (const unsigned char* p = reinterpret_cast<const unsigned char*>(s); *p; ++p) out.push_back(*p);
            return out;
        };

        // Null / empty / zero-length spans.
        expect(anim::crc32_utf16(nullptr, 0) == anim::crc32("", 0), "utf16 crc32: null pointer matches empty");
        expect(managed::SpanUtf8(nullptr).empty(), "SpanUtf8: null wrapper is empty");
        {
            managed::ManagedSpanWrapper neg{reinterpret_cast<void*>(uintptr_t(1)), -5};
            expect(managed::SpanUtf8(&neg).empty(), "SpanUtf8: negative length is empty");
        }
        check_utf16_case("utf16 parity: empty", {});
        check_utf16_case("utf16 parity: short ASCII param", ascii_u16("WalkSpeed"));
        check_utf16_case("utf16 parity: dotted ASCII state path", ascii_u16("Base Layer.Combat.Attack_01"));
        {
            std::vector<uint16_t> long_ascii(300);
            for (size_t i = 0; i < long_ascii.size(); i++) long_ascii[i] = uint16_t('a' + (i % 26));
            check_utf16_case("utf16 parity: long ASCII (>128 stack buffer)", long_ascii);
        }
        check_utf16_case("utf16 parity: embedded NUL", {'A', 0, 'B', 'C'});
        check_utf16_case("utf16 parity: 2-byte UTF-8 boundaries", {0x0080, 0x00e9, 0x0416, 0x07ff});
        check_utf16_case("utf16 parity: 3-byte UTF-8 boundaries", {0x0800, 0x4e2d, 0xfffd, 0xffff});
        // Valid surrogate pairs: U+10000 (D800 DC00), U+1F600 (D83D DE00), U+10FFFF (DBFF DFFF).
        check_utf16_case("utf16 parity: surrogate pairs (4-byte UTF-8)",
                         {0xd800, 0xdc00, 0xd83d, 0xde00, 0xdbff, 0xdfff});
        // Lone surrogates and reversed surrogate pair (must match managed::utf16_to_utf8 identically).
        check_utf16_case("utf16 parity: lone high surrogate mid-string", {'x', 0xd800, 'y'});
        check_utf16_case("utf16 parity: lone high surrogate at end", {'x', 0xdbff});
        check_utf16_case("utf16 parity: lone low surrogate", {'x', 0xdc00, 'y'});
        check_utf16_case("utf16 parity: reversed surrogate pair", {0xdc00, 0xd800});
        // Mixed ASCII prefix + multi-byte + surrogate pair + ASCII suffix (fits in stack buffer).
        check_utf16_case("utf16 parity: mixed ASCII + UTF-8 + surrogate",
                         {'H', 'i', '_', 0x00e9, 0x4e2d, 0xd83d, 0xde00, '_', '1'});
        // Long non-ASCII string (>42 code units -> exercises SpanUtf8 heap fallback).
        {
            std::vector<uint16_t> long_uni(60, 0x4e2d);
            check_utf16_case("utf16 parity: long non-ASCII (heap fallback)", long_uni);
        }

        // LayerMask::NameToLayer parity via SpanUtf8.
        assets::Settings s;
        s.layers.resize(32);
        s.layers[0] = "Default";
        s.layers[8] = "Ground";
        s.layers[15] = "EnemyHitbox";
        s.layers[31] = "Étage";  // UTF-8 2-byte char
        auto layer_of_u16 = [&](const std::vector<uint16_t>& u16) {
            managed::ManagedSpanWrapper span{u16.empty() ? nullptr : const_cast<uint16_t*>(u16.data()),
                                             int32_t(u16.size())};
            return assets::name_to_layer(s, managed::SpanUtf8(&span).view());
        };
        expect(layer_of_u16({}) == -1 && layer_of_u16(ascii_u16("Missing")) == -1,
               "NameToLayer via SpanUtf8: empty and unknown return -1");
        expect(layer_of_u16(ascii_u16("Default")) == 0 && layer_of_u16(ascii_u16("Ground")) == 8 &&
                   layer_of_u16(ascii_u16("EnemyHitbox")) == 15,
               "NameToLayer via SpanUtf8: ASCII layers resolve identically");
        expect(layer_of_u16({0x00c9, 't', 'a', 'g', 'e'}) == 31,
               "NameToLayer via SpanUtf8: non-ASCII layer name resolves identically");

        // Tag lookup / interning parity via SpanUtf8.
        const std::vector<uint16_t> tag_u16 = {'Z', 'e', 'r', 'o', 'A', 'l', 'l', 'o', 'c', '_', 0x00e9};
        managed::ManagedSpanWrapper tag_span{const_cast<uint16_t*>(tag_u16.data()), int32_t(tag_u16.size())};
        const managed::SpanUtf8 tag_sv(&tag_span);
        expect(find_tag_id(tag_sv.view()) == -1, "find_tag_id via SpanUtf8: unknown tag returns -1");
        const uint16_t tid = intern_tag(tag_sv.view());
        expect(tid != 0 && find_tag_id(tag_sv.view()) == int32_t(tid) &&
                   find_tag_id(managed::to_utf8(&tag_span)) == int32_t(tid),
               "intern_tag / find_tag_id via SpanUtf8 matches managed::to_utf8");
    }

    // 32. Fast icalls, dedicated anim_asset_retire_epoch, override_version, cached state_length,
    //     hashed parameter_index, multi-layer zero-weight fast path, direct PPtr writes, and curve cursor hint.
    {
        auto pos_binding = [&](const char* path) {
            anim::Binding b;
            b.path = path && *path ? h(path) : 0;
            b.attribute = anim::kTransformPosition;
            b.type_id = 4;
            b.curves = 3;
            return b;
        };
        auto prop_binding = [&](const char* path, int32_t type_id, const char* attr) {
            anim::Binding b;
            b.path = path && *path ? h(path) : 0;
            b.attribute = h(attr);
            b.type_id = type_id;
            b.curves = 1;
            return b;
        };
        auto finalize_ctrl = [](RuntimeAnimatorController* c) {
            std::const_pointer_cast<anim::ControllerData>(c->data)->finalize();
        };

        // 32a. Dedicated anim_asset_retire_epoch & sprite_retire_epoch isolation + live override swap mid-playback.
        {
            auto d_base = std::make_shared<anim::ClipData>();
            d_base->bindings = {pos_binding("sub")};
            d_base->constants = {1.0f, 0.0f, 0.0f};
            auto* c_base = make_clip("ov32-base", 1.0f, true, d_base);

            auto d_a = std::make_shared<anim::ClipData>();
            d_a->bindings = {pos_binding("sub")};
            d_a->constants = {5.0f, 0.0f, 0.0f};
            auto* c_a = make_clip("ov32-a", 2.0f, true, d_a);

            auto d_b = std::make_shared<anim::ClipData>();
            d_b->bindings = {pos_binding("sub")};
            d_b->constants = {9.0f, 0.0f, 0.0f};
            auto* c_b = make_clip("ov32-b", 4.0f, false, d_b);

            anim::StateMachine sm;
            sm.states = {state("Main", 0)};
            auto* base_c = make_ctrl({c_base}, {}, {sm}, {anim::Layer{}});
            finalize_ctrl(base_c);

            auto* ov_c = new RuntimeAnimatorController(ClassID::AnimatorOverrideController);
            ov_c->base_controller = base_c;
            const uint64_t ov_ver0 = ov_c->override_version();
            ov_c->overrides.set_override(c_base, c_a);
            expect(ov_c->override_version() > ov_ver0, "32a: set_override bumps override_version");

            auto* root32 = make_go("root32a", nullptr);
            auto* sub32 = make_go("sub", root32->transform())->transform();
            auto* anim32 = new Animator();
            anim32->controller = ov_c;
            root32->add_component(anim32);
            anim32->ensure_initialized();

            anim::update_one(anim32, 0.1f);
            anim::StateInfo si{};
            expect(anim::state_info(anim32, 0, false, &si) && near(si.length, 2.0f) && si.loop == 1 &&
                       near(sub32->local_position.x, 5.0f),
                   "32a: override controller plays initial override and caches state_length");

            // Unrelated GameObject retirement must NOT bump anim_asset_retire_epoch or sprite_retire_epoch.
            const uint64_t asset_ep0 = anim_asset_retire_epoch();
            const uint64_t sprite_ep0 = sprite_retire_epoch();
            auto* unrelated = make_go("particle-vfx", nullptr);
            retire_object(unrelated);
            flush_graveyard();
            expect(anim_asset_retire_epoch() == asset_ep0 && sprite_retire_epoch() == sprite_ep0,
                   "32a: unrelated GameObject destroy does not bump anim_asset_retire_epoch or sprite_retire_epoch");

            // Live swap mid-playback via set_override must invalidate override & state_length caches immediately.
            const uint64_t ov_ver1 = ov_c->override_version();
            ov_c->overrides.set_override(c_base, c_b);
            expect(ov_c->override_version() > ov_ver1, "32a: second set_override bumps override_version");
            expect(anim::state_info(anim32, 0, false, &si) && near(si.length, 4.0f) && si.loop == 0,
                   "32a: state_info reflects live override swap immediately before next tick");
            anim::update_one(anim32, 0.1f);
            expect(near(sub32->local_position.x, 9.0f),
                   "32a: pose reflects live override swap immediately on next tick");

            // Clearing override reverts immediately to base clip.
            ov_c->overrides.set_override(c_base, nullptr);
            expect(anim::state_info(anim32, 0, false, &si) && near(si.length, 1.0f) && si.loop == 1,
                   "32a: clearing override reverts state_info length and loop immediately");
            anim::update_one(anim32, 0.1f);
            expect(near(sub32->local_position.x, 1.0f),
                   "32a: clearing override reverts pose to base clip immediately");

            retire_object(anim32);
            retire_object(sub32->game_object);
            retire_object(root32);
            retire_object(ov_c);
            retire_object(base_c);
            retire_object(c_b);
            retire_object(c_a);
            retire_object(c_base);
            flush_graveyard();
        }

        // 32b. Cached state_length() updates immediately after BlendTree parameter mutations.
        {
            auto d_short = std::make_shared<anim::ClipData>();
            d_short->bindings = {pos_binding("sub")};
            d_short->constants = {0.0f, 0.0f, 0.0f};
            auto* c_short = make_clip("bt32-short", 1.0f, false, d_short);

            auto d_long = std::make_shared<anim::ClipData>();
            d_long->bindings = {pos_binding("sub")};
            d_long->constants = {10.0f, 0.0f, 0.0f};
            auto* c_long = make_clip("bt32-long", 3.0f, true, d_long);

            anim::BlendTree bt;
            anim::BlendNode root_n;
            root_n.type = anim::kBlend1D;
            root_n.param_x = h("Blend");
            root_n.children = {1, 2};
            root_n.thresholds = {0.0f, 1.0f};
            anim::BlendNode leaf0;
            leaf0.clip_index = 0;
            anim::BlendNode leaf1;
            leaf1.clip_index = 1;
            bt.nodes = {root_n, leaf0, leaf1};

            anim::State st_bt;
            st_bt.name_hash = st_bt.path_hash = st_bt.full_path_hash = h("Move");
            st_bt.blend_tree_index = {0};
            st_bt.blend_trees = {bt};

            anim::StateMachine sm;
            auto scaled = st_bt;
            scaled.name_hash = scaled.path_hash = scaled.full_path_hash = h("Scaled");
            scaled.blend_trees[0].nodes[2].duration = 0.5f;
            scaled.speed = 2.0f;
            sm.states = {st_bt, scaled};
            auto* bt_ctrl = make_ctrl({c_short, c_long}, {param("Blend", anim::kParamFloat)}, {sm}, {anim::Layer{}});
            finalize_ctrl(bt_ctrl);

            auto* r32b = make_go("root32b", nullptr);
            auto* s32b = make_go("sub", r32b->transform())->transform();
            auto* a32b = new Animator();
            a32b->controller = bt_ctrl;
            r32b->add_component(a32b);
            a32b->ensure_initialized();

            anim::StateInfo si{};
            expect(anim::state_info(a32b, 0, false, &si) && near(si.length, 1.0f) && si.loop == 0,
                   "32b: initial BlendTree state_info length is 1.0");
            // Repeated query hits cache cleanly.
            expect(anim::state_info(a32b, 0, false, &si) && near(si.length, 1.0f),
                   "32b: repeated BlendTree state_info hit returns exact length");

            // Mutate Blend parameter without stepping: state_info length must update immediately!
            anim::set_float(a32b, int32_t(h("Blend")), 0.5f);
            expect(anim::state_info(a32b, 0, false, &si) && near(si.length, 2.0f) && si.loop == 1,
                   "32b: BlendTree state_info length updates immediately after set_float(0.5)");

            anim::set_float(a32b, int32_t(h("Blend")), 1.0f);
            expect(anim::state_info(a32b, 0, false, &si) && near(si.length, 3.0f) && si.loop == 1,
                   "32b: BlendTree state_info length updates immediately after set_float(1.0)");

            // set_float_damp must also bump param_version and update state_info length immediately.
            anim::set_float_damp(a32b, int32_t(h("Blend")), 0.0f, 0.1f, 0.1f);
            const float expected_blend = .5f;
            const float expected_len = (1.0f - expected_blend) * 1.0f + expected_blend * 3.0f;
            expect(anim::state_info(a32b, 0, false, &si) && near(si.length, expected_len, 2e-3f),
                   "32b: BlendTree state_info length updates immediately after set_float_damp");
            anim::set_float_damp(a32b, int32_t(h("Blend")), 1.0f, .1f, 1.0f / 60);
            expect(near(anim::get_float(a32b, int32_t(h("Blend"))), 4.0f / 7),
                   "32b: a 60 Hz step with 100 ms damping covers one seventh of the remaining distance");

            anim::set_float(a32b, int32_t(h("Blend")), 0.5f);
            anim::play(a32b, int32_t(h("Scaled")), 0, 0, false);
            anim::update_one(a32b, 0);
            anim::update_one(a32b, 0.125f);
            expect(anim::state_info(a32b, 0, false, &si) && near(si.length, 0.625f) && near(si.normalized_time, 0.2f),
                   "32b: scale the three-second child before weighting, then apply the state rate once");
            anim::set_float(a32b, int32_t(h("Blend")), 1.0f);
            expect(anim::state_info(a32b, 0, false, &si) && near(si.length, 0.75f),
                   "32b: a scaled child retains its duration when the weight changes");

            retire_object(a32b);
            retire_object(s32b->game_object);
            retire_object(r32b);
            retire_object(bt_ctrl);
            retire_object(c_long);
            retire_object(c_short);
            flush_graveyard();
        }

        // 32c. Multi-layer Animator where layer 1 weight toggles 0 -> 1 -> 0:
        //      layer 1 state machine still advances at weight 0, pose/events compose at weight 1,
        //      and returns cleanly to layer 0 single-clip fast path at weight 0.
        {
            auto d_l0 = std::make_shared<anim::ClipData>();
            d_l0->bindings = {pos_binding("sub")};
            d_l0->constants = {2.0f, 0.0f, 0.0f};
            auto* c_l0 = make_clip("ml32-l0", 1.0f, true, d_l0);

            auto d_l1a = std::make_shared<anim::ClipData>();
            d_l1a->bindings = {prop_binding("sub", 212, "m_Color.a")};
            d_l1a->constants = {0.25f};
            anim::Event ev_l1a;
            ev_l1a.time = 0.2f;
            ev_l1a.function = "L1A_Event";
            d_l1a->events = {ev_l1a};
            auto* c_l1a = make_clip("ml32-l1a", 1.0f, false, d_l1a);

            auto d_l1b = std::make_shared<anim::ClipData>();
            d_l1b->bindings = {prop_binding("sub", 212, "m_Color.a")};
            d_l1b->constants = {0.1f};
            anim::Event ev_l1b;
            ev_l1b.time = 0.2f;
            ev_l1b.function = "L1B_Event";
            d_l1b->events = {ev_l1b};
            auto* c_l1b = make_clip("ml32-l1b", 1.0f, true, d_l1b);

            anim::StateMachine sm0;
            sm0.states = {state("BaseIdle", 0)};

            anim::StateMachine sm1;
            auto st1a = state("OverlayA", 1);
            st1a.transitions = {go_to(1, {when("SwapL1")})};
            auto st1b = state("OverlayB", 2);
            sm1.states = {st1a, st1b};

            anim::Layer layer0;
            layer0.state_machine = 0;
            layer0.default_weight = 1.0f;
            anim::Layer layer1;
            layer1.state_machine = 1;
            layer1.default_weight = 0.0f;
            layer1.blending = anim::kLayerOverride;

            auto* ml_ctrl = make_ctrl({c_l0, c_l1a, c_l1b}, {param("SwapL1", anim::kParamTrigger)}, {sm0, sm1},
                                      {layer0, layer1});
            finalize_ctrl(ml_ctrl);

            auto run_ml = [&](int skip_mode) {
                anim::set_skip_unchanged_for_test(skip_mode);
                g_event_log.clear();
                auto* r = make_go("ml32-root", nullptr);
                auto* s = make_go("sub", r->transform());
                auto* sr = new render::SpriteRenderer();
                sr->color = {1.0f, 1.0f, 1.0f, 0.9f};
                s->add_component(sr);
                auto* an = new Animator();
                an->controller = ml_ctrl;
                r->add_component(an);
                an->ensure_initialized();
                g_log_target = r;

                // Phase 1: Layer 1 weight == 0. Layer 0 runs single-clip fast path; layer 1 still advances SM,
                // does NOT modify color.a (stays default 0.9), and does NOT fire L1A_Event.
                anim::update_one(an, 0.3f);
                anim::update_one(an, 0.1f);
                anim::StateInfo si1_p1{};
                anim::state_info(an, 1, false, &si1_p1);
                const float x_p1 = s->transform()->local_position.x;
                const float a_p1 = sr->color.a;
                const size_t ev_p1 = g_event_log.size();

                // Trigger transition on layer 1 while layer 1 weight is STILL 0: SM must transition to OverlayB!
                anim::set_trigger(an, int32_t(h("SwapL1")), true);
                anim::update_one(an, 0.05f);
                anim::StateInfo si1_p1b{};
                anim::state_info(an, 1, false, &si1_p1b);

                // Phase 2: Toggle layer 1 weight 0 -> 1. OverlayB composes color.a = 0.1 and fires L1B_Event at 0.2.
                anim::set_layer_weight(an, 1, 1.0f);
                anim::update_one(an, 0.25f);
                const float x_p2 = s->transform()->local_position.x;
                const float a_p2 = sr->color.a;
                const bool got_l1b_event =
                    std::find(g_event_log.begin(), g_event_log.end(), "L1B_Event") != g_event_log.end();

                // Phase 3: Toggle layer 1 weight 1 -> 0. Layer 0 restores default color.a = 0.9 cleanly.
                anim::set_layer_weight(an, 1, 0.0f);
                anim::update_one(an, 0.1f);
                const float x_p3 = s->transform()->local_position.x;
                const float a_p3 = sr->color.a;
                anim::StateInfo si1_p3{};
                anim::state_info(an, 1, false, &si1_p3);

                g_log_target = nullptr;
                retire_object(an);
                retire_object(sr);
                retire_object(s);
                retire_object(r);
                flush_graveyard();
                return std::make_tuple(si1_p1.normalized_time, x_p1, a_p1, ev_p1, si1_p1b.short_name_hash, x_p2, a_p2,
                                       got_l1b_event, x_p3, a_p3, si1_p3.normalized_time);
            };

            auto res_off = run_ml(0);
            auto res_on = run_ml(1);
            anim::set_skip_unchanged_for_test(-1);

            expect(near(std::get<0>(res_on), 0.4f) && near(std::get<1>(res_on), 2.0f) &&
                       near(std::get<2>(res_on), 0.9f) && std::get<3>(res_on) == 0,
                   "32c: at layer 1 weight 0, layer 1 SM advances without composing pose or firing events");
            expect(std::get<4>(res_on) == int32_t(h("OverlayB")),
                   "32c: layer 1 transitions fire while layer 1 weight is 0");
            expect(near(std::get<5>(res_on), 2.0f) && near(std::get<6>(res_on), 0.1f) && std::get<7>(res_on),
                   "32c: toggling layer 1 weight 0 -> 1 composes OverlayB pose and fires events");
            expect(near(std::get<8>(res_on), 2.0f) && near(std::get<9>(res_on), 0.9f) &&
                       std::get<10>(res_on) > 0.3f,
                   "32c: toggling layer 1 weight 1 -> 0 restores layer 0 defaults cleanly and keeps advancing SM");
            expect(res_on == res_off, "32c: multi-layer 0->1->0 fast path matches skip=off bit-for-bit");

            retire_object(ml_ctrl);
            retire_object(c_l1b);
            retire_object(c_l1a);
            retire_object(c_l0);
            flush_graveyard();
        }

        // 32d. ControllerData::parameter_index hashed lookup (collisions, hash 0, duplicates, missing, unfinalized).
        {
            anim::ControllerData cd;
            // Construct parameters including hash == 0, duplicate hash (first must win), and 20 distinct hashes
            // plus deliberate modular collisions (multiples of 64/inverse Knuth step).
            cd.parameters.push_back({0u, anim::kParamBool, 0, 0, false});
            cd.parameters.push_back({100u, anim::kParamFloat, 1.0f, 0, false});
            cd.parameters.push_back({100u, anim::kParamFloat, 2.0f, 0, false});  // duplicate: index 1 must win
            for (uint32_t k = 0; k < 24; k++) {
                // Force many keys to share high/low bits to exercise linear probing chains.
                cd.parameters.push_back({(k << 26) | 0x12345u, anim::kParamInt, 0, int32_t(k), false});
            }
            for (uint32_t k = 0; k < 16; k++) {
                const std::string nm = "Param_" + std::to_string(k);
                cd.parameters.push_back({anim::crc32(nm), anim::kParamFloat, float(k), 0, false});
            }

            // Unfinalized fallback check:
            expect(cd.parameter_index(0u) == 0 && cd.parameter_index(100u) == 1 && cd.parameter_index(999999u) == -1,
                   "32d: unfinalized parameter_index falls back cleanly");

            // Finalized O(1) hash table check:
            cd.finalize();
            bool all_ok = !cd.param_hash_table.empty();
            if (cd.parameter_index(0u) != 0) all_ok = false;
            if (cd.parameter_index(100u) != 1) all_ok = false;
            for (size_t i = 3; i < cd.parameters.size(); i++) {
                if (cd.parameter_index(cd.parameters[i].hash) != int32_t(i)) all_ok = false;
                if (cd.parameter(cd.parameters[i].hash) != &cd.parameters[i]) all_ok = false;
            }
            // Missing hashes (including ones colliding on the same home buckets):
            for (uint32_t miss : {1u, 2u, 99u, 101u, 0xffffffffu, 0x12346u, anim::crc32("MissingParam")}) {
                if (cd.parameter_index(miss) != -1 || cd.parameter(miss) != nullptr) all_ok = false;
            }
            expect(all_ok, "32d: finalized hashed parameter_index handles hash 0, duplicates, collisions, and misses");

            // Empty parameter list stays safe.
            anim::ControllerData empty_cd;
            empty_cd.finalize();
            expect(empty_cd.parameter_index(0u) == -1 && empty_cd.parameter_index(h("X")) == -1,
                   "32d: empty ControllerData parameter_index returns -1");
        }

        // 32e. Destroying an AnimationClip or RuntimeAnimatorController invalidates cached pointers safely.
        {
            auto d_c = std::make_shared<anim::ClipData>();
            d_c->bindings = {pos_binding("sub")};
            d_c->constants = {3.0f, 0.0f, 0.0f};
            auto* c32 = make_clip("retire32-clip", 2.5f, true, d_c);

            anim::StateMachine sm;
            sm.states = {state("Run", 0)};
            auto* base32 = make_ctrl({c32}, {param("Flag", anim::kParamBool)}, {sm}, {anim::Layer{}});
            finalize_ctrl(base32);

            auto* ov32 = new RuntimeAnimatorController(ClassID::AnimatorOverrideController);
            ov32->base_controller = base32;

            auto* r32e = make_go("root32e", nullptr);
            auto* s32e = make_go("sub", r32e->transform())->transform();
            auto* a32e = new Animator();
            a32e->controller = ov32;
            r32e->add_component(a32e);
            a32e->ensure_initialized();

            anim::update_one(a32e, 0.1f);
            anim::set_bool(a32e, int32_t(h("Flag")), true);
            anim::StateInfo si{};
            expect(anim::state_info(a32e, 0, false, &si) && near(si.length, 2.5f) &&
                       anim::get_bool(a32e, int32_t(h("Flag"))),
                   "32e: warm controller/clip caches before retirement");

            // Retire the AnimationClip (without flushing graveyard first): asset epoch must bump and length falls back to 1.0.
            const uint64_t ep_before_clip = anim_asset_retire_epoch();
            retire_object(c32);
            expect(anim_asset_retire_epoch() > ep_before_clip,
                   "32e: retiring AnimationClip bumps anim_asset_retire_epoch");
            expect(anim::state_info(a32e, 0, false, &si) && near(si.length, 1.0f) && si.loop == 0,
                   "32e: state_info safely drops cached AnimationClip length immediately on retire");
            anim::update_one(a32e, 0.1f);
            flush_graveyard();

            // Retire the base RuntimeAnimatorController: asset epoch must bump and icalls must safely drop runtime.
            const uint64_t ep_before_base = anim_asset_retire_epoch();
            retire_object(base32);
            expect(anim_asset_retire_epoch() > ep_before_base,
                   "32e: retiring base RuntimeAnimatorController bumps anim_asset_retire_epoch");
            expect(!anim::state_info(a32e, 0, false, &si) && !anim::is_in_transition(a32e, 0) &&
                       !anim::set_bool(a32e, int32_t(h("Flag")), false),
                   "32e: icalls safely handle retired base controller before graveyard flush");
            flush_graveyard();
            expect(!anim::state_info(a32e, 0, false, &si),
                   "32e: icalls stay safe after base controller graveyard flush");

            // Test retiring an Animator's direct controller too.
            auto* base32b = make_ctrl({}, {param("Flag", anim::kParamBool)}, {sm}, {anim::Layer{}});
            finalize_ctrl(base32b);
            anim::set_controller(a32e, base32b);
            expect(anim::set_bool(a32e, int32_t(h("Flag")), true) && anim::get_bool(a32e, int32_t(h("Flag"))),
                   "32e: direct controller runtime warm");
            retire_object(base32b);
            expect(!anim::state_info(a32e, 0, false, &si) && !anim::get_bool(a32e, int32_t(h("Flag"))),
                   "32e: retiring direct RuntimeAnimatorController invalidates cached runtime safely");

            retire_object(a32e);
            retire_object(s32e->game_object);
            retire_object(r32e);
            retire_object(ov32);
            flush_graveyard();
        }

        // 32f. Direct PPtr Sprite writes + unrelated destroy isolation + streamed curve cursor hint bit-exactness.
        {
            auto* sp0 = new render::Sprite();
            auto* sp1 = new render::Sprite();
            auto d_sp = std::make_shared<anim::ClipData>();
            auto b_sp = prop_binding("viz", 212, "m_Sprite");
            b_sp.custom_type = anim::kCustomSpriteRenderer;
            b_sp.is_pptr = true;
            b_sp.first_curve = 0;
            d_sp->bindings = {b_sp};
            add_streamed_curve(*d_sp, {{0.0f, 0.0f}, {0.2f, 1.0f}, {0.4f, 0.0f}, {0.6f, 1.0f}}, false);
            d_sp->continuous_streamed_count = 0;  // discrete streamed curve
            d_sp->pptrs.resize(2);
            d_sp->pptr_ids = {sp0->instance_id, sp1->instance_id};
            d_sp->pptr_resolved = {1, 1};
            auto* c_sp = make_clip("sp32-flip", 0.8f, false, d_sp);

            anim::StateMachine sm;
            sm.states = {state("Flip", 0)};
            auto* sp_ctrl = make_ctrl({c_sp}, {}, {sm}, {anim::Layer{}});
            finalize_ctrl(sp_ctrl);

            auto* r32f = make_go("root32f", nullptr);
            auto* v32f = make_go("viz", r32f->transform());
            auto* sr32f = new render::SpriteRenderer();
            v32f->add_component(sr32f);
            auto* a32f = new Animator();
            a32f->controller = sp_ctrl;
            r32f->add_component(a32f);
            a32f->ensure_initialized();

            anim::update_one(a32f, 0.05f);  // t=0.05 -> sp0
            const bool got_sp0 = (sr32f->sprite == sp0);
            anim::update_one(a32f, 0.20f);  // t=0.25 -> sp1 (direct Object* write)
            const bool got_sp1 = (sr32f->sprite == sp1);
            anim::update_one(a32f, 0.80f);  // t=0.80 (clamped) -> sp1
            // Unrelated GameObject destroy keeps Sprite PPtr single-clip cache intact.
            auto* dummy = make_go("dummy32f", nullptr);
            retire_object(dummy);
            flush_graveyard();
            anim::update_one(a32f, 0.05f);
            const bool kept_sp1 = (sr32f->sprite == sp1);
            // Retiring sp1 clears sprite immediately.
            retire_object(sp1);
            anim::update_one(a32f, 0.05f);
            const bool cleared_sp1 = (sr32f->sprite == nullptr);
            expect(got_sp0 && got_sp1 && kept_sp1 && cleared_sp1,
                   "32f: direct PPtr Sprite writes work, survive unrelated destroy, and clear on Sprite retire");

            // Curve segment cursor hint bit-exactness vs binary search (sample_curve) across forward, reverse,
            // jumps, boundaries, duplicate key times, and NaN.
            anim::ClipData cur_d;
            add_streamed_curve(cur_d, {{0.0f, 1.0f}, {0.1f, 2.0f}, {0.2f, 5.0f}, {0.2f, 8.0f}, {0.5f, -3.0f}, {1.0f, 4.0f}},
                               true);
            add_streamed_curve(cur_d, {{0.0f, 0.0f}, {0.25f, 1.0f}, {0.5f, 2.0f}, {0.75f, 3.0f}}, false);
            cur_d.continuous_streamed_count = 1;
            const float probe_ts[] = {-1.0f, 0.0f, 0.05f, 0.1f, 0.15f, 0.2f, 0.25f, 0.3f, 0.5f, 0.75f, 1.0f, 2.0f,
                                      0.5f,  0.2f, 0.0f,  0.9f, 0.1f,  0.6f, std::numeric_limits<float>::quiet_NaN(),
                                      0.2f,  0.25f};
            bool exact = true;
            float buf[2] = {};
            for (float t : probe_ts) {
                cur_d.sample(t, buf);
                for (uint32_t ci = 0; ci < 2; ci++) {
                    const float ref = cur_d.sample_curve(ci, t);
                    uint32_t b_got = 0, b_ref = 0;
                    std::memcpy(&b_got, &buf[ci], 4);
                    std::memcpy(&b_ref, &ref, 4);
                    if (b_got != b_ref) exact = false;
                }
            }
            expect(exact, "32f: streamed curve cursor hint is bit-exact with binary search across all query patterns");

            retire_object(a32f);
            retire_object(sr32f);
            retire_object(v32f);
            retire_object(r32f);
            retire_object(sp_ctrl);
            retire_object(c_sp);
            retire_object(sp0);
            flush_graveyard();
        }

        // 32g. Regressions: BlendTree clip replacement invalidates LayerLengthCache; synchronous OnBecameInvisible
        //      from RendererEnabled refreshes asset_epoch for later Animators in the same update pass; and Euler
        //      rotations match bit-for-bit between zero-weight single-clip fast paths and general blending.
        {
            // (1) BlendTree clip replacement in controller->clips after retire + cache warm (24f BlendTree variant).
            auto d_empty = std::make_shared<anim::ClipData>();
            auto* bt_c1 = make_clip("bt32g-1s", 1.0f, false, d_empty);
            auto* bt_c3 = make_clip("bt32g-3s", 3.0f, true, d_empty);

            anim::BlendTree bt;
            anim::BlendNode root_n;
            root_n.type = 0;  // 1D
            root_n.param_x = h("Blend");
            root_n.children = {1, 2};
            root_n.thresholds = {0.0f, 1.0f};
            anim::BlendNode leaf0;
            leaf0.clip_index = 0;
            anim::BlendNode leaf1;
            leaf1.clip_index = 1;
            bt.nodes = {root_n, leaf0, leaf1};

            anim::State st_bt;
            st_bt.name_hash = st_bt.path_hash = st_bt.full_path_hash = h("Blend");
            st_bt.speed = 1.0f;
            st_bt.blend_tree_index = {0};
            st_bt.blend_trees = {bt};
            anim::StateMachine sm_bt;
            sm_bt.states = {st_bt};
            auto p_blend = param("Blend", anim::kParamFloat);
            p_blend.default_float = 0.5f;
            auto* bt_ctrl = make_ctrl({bt_c1, bt_c3}, {p_blend}, {sm_bt}, {anim::Layer{}});
            finalize_ctrl(bt_ctrl);

            auto* r_bt = make_go("root32g-bt", nullptr);
            auto* a_bt = new Animator();
            a_bt->controller = bt_ctrl;
            r_bt->add_component(a_bt);
            a_bt->ensure_initialized();

            anim::StateInfo si{};
            expect(anim::state_info(a_bt, 0, false, &si) && near(si.length, 2.0f) && si.loop == 1,
                   "32g: equal-weight BlendTree starts at length 2.0s, loop=1");

            retire_object(bt_c3);
            flush_graveyard();
            expect(bt_ctrl->clips[1] == nullptr, "32g: retiring second BlendTree clip clears controller slot");
            expect(anim::state_info(a_bt, 0, false, &si) && near(si.length, 1.0f) && si.loop == 0,
                   "32g: state_info caches remaining 1.0s non-looping clip after retire");

            auto* bt_c5 = make_clip("bt32g-5s", 5.0f, true, d_empty);
            bt_ctrl->clips[1] = bt_c5;  // repopulate empty slot without changing parameters or retiring anything
            expect(anim::state_info(a_bt, 0, false, &si) && near(si.length, 3.0f) && si.loop == 1,
                   "32g: repopulating BlendTree clip slot immediately updates cached length to 3.0s and loop=1");

            // (2) Synchronous OnBecameInvisible callback from Animator A's RendererEnabled write retiring Animator B's
            //     clip in the same anim::update() pass must refresh asset_epoch before Animator B evaluates.
            auto* bt_b1 = make_clip("bt32g-b1", 1.0f, false, d_empty);
            auto* bt_b3 = make_clip("bt32g-b3", 3.0f, false, d_empty);
            auto* ctrl_b = make_ctrl({bt_b1, bt_b3}, {p_blend}, {sm_bt}, {anim::Layer{}});
            finalize_ctrl(ctrl_b);

            auto d_vis = std::make_shared<anim::ClipData>();
            auto b_en = prop_binding("", 212, "m_Enabled");
            b_en.custom_type = 0;
            d_vis->bindings = {b_en};
            d_vis->constants = {0.0f};  // disables SpriteRenderer
            auto* c_vis = make_clip("vis32g-off", 1.0f, true, d_vis);
            anim::StateMachine sm_vis;
            sm_vis.states = {state("Off", 0)};
            auto* ctrl_a = make_ctrl({c_vis}, {}, {sm_vis}, {anim::Layer{}});
            finalize_ctrl(ctrl_a);

            // Create A before B so A evaluates first in creation order during anim::update().
            auto* go_a = make_go("root32g-a", nullptr);
            auto* sr_a = new render::SpriteRenderer();
            sr_a->enabled = true;
            go_a->add_component(sr_a);
            auto* anim_a = new Animator();
            anim_a->controller = ctrl_a;
            go_a->add_component(anim_a);
            anim_a->ensure_initialized();

            auto* go_b = make_go("root32g-b", nullptr);
            auto* anim_b = new Animator();
            anim_b->controller = ctrl_b;
            go_b->add_component(anim_b);
            anim_b->ensure_initialized();

            // Pre-bind Animator B (so evaluate() won't refresh asset_epoch via lazy binding) and warm its
            // LayerLengthCache at 2.0s (equal weight of 1s and 3s) without stepping A yet.
            anim::update_one(anim_b, 0.0f);
            expect(anim::state_info(anim_b, 0, false, &si) && near(si.length, 2.0f),
                   "32g: Animator B bound and warmed at 2.0s before update pass");

            // Mark sr_a visible and hook OnBecameInvisible to retire bt_b3 synchronously.
            // Use AnimationForgetBatch around anim::update() so controller->clips[1] stays intact during the pass,
            // strictly isolating the callback asset_epoch refresh!
            static AnimationClip* g_clip_to_retire = nullptr;
            static int g_invis_fired = 0;
            g_clip_to_retire = bt_b3;
            g_invis_fired = 0;
            render::visibility_track_became_messages();
            sr_a->seen_frame = render::detail::g_visibility.frame;
            render::detail::visibility_entered(sr_a);
            render::visibility_after_cull();
            render::set_visibility_message_hook([](GameObject*, render::VisibilityMessage msg) {
                if (msg == render::VisibilityMessage::BecameInvisible && g_clip_to_retire) {
                    ++g_invis_fired;
                    retire_object(g_clip_to_retire);
                    g_clip_to_retire = nullptr;
                }
            });
            {
                AnimationForgetBatch forget_batch(true);
                anim::update(0.5f, 1.0f, 0.5f);
            }
            render::set_visibility_message_hook(nullptr);
            // If B refreshed asset_epoch, dt=0.5f over remaining 1.0s clip advances normalized_time to 0.50 (not 0.25!).
            expect(g_invis_fired == 1 && anim::state_info(anim_b, 0, false, &si) && near(si.length, 1.0f) &&
                       near(si.normalized_time, 0.5f),
                   "32g: synchronous OnBecameInvisible clip retirement refreshes asset_epoch for later Animator B");

            // (3) Constant Euler (0, 0, 90) and raw Quaternion (0, 0, 0.5, 0.5) on base layer + color-only upper
            //     layer: bit-identical quat across weight 0/1.
            auto d_euler = std::make_shared<anim::ClipData>();
            anim::Binding b_eul;
            b_eul.path = 0;
            b_eul.attribute = anim::kTransformEuler;
            b_eul.type_id = 4;
            b_eul.curves = 3;
            d_euler->bindings = {b_eul};
            d_euler->constants = {0.0f, 0.0f, 90.0f};
            auto* c_euler = make_clip("euler32g-90", 1.0f, true, d_euler);

            auto d_quat = std::make_shared<anim::ClipData>();
            anim::Binding b_quat;
            b_quat.path = 0;
            b_quat.attribute = anim::kTransformRotation;
            b_quat.type_id = 4;
            b_quat.curves = 4;
            d_quat->bindings = {b_quat};
            d_quat->constants = {0.0f, 0.0f, 0.5f, 0.5f};
            auto* c_quat = make_clip("quat32g-half", 1.0f, true, d_quat);

            auto d_col = std::make_shared<anim::ClipData>();
            d_col->bindings = {prop_binding("", 212, "m_Color.r")};
            d_col->constants = {0.25f};
            auto* c_col = make_clip("col32g", 1.0f, true, d_col);

            anim::StateMachine sm_e0, sm_e1;
            sm_e0.states = {state("Rot", 0)};
            sm_e1.states = {state("Tint", 1)};
            anim::Layer l_e0, l_e1;
            l_e0.state_machine = 0;
            l_e1.state_machine = 1;
            l_e1.default_weight = 0.0f;
            auto* ctrl_e = make_ctrl({c_euler, c_col}, {}, {sm_e0, sm_e1}, {l_e0, l_e1});
            finalize_ctrl(ctrl_e);

            auto* go_e = make_go("root32g-euler", nullptr);
            auto* sr_e = new render::SpriteRenderer();
            go_e->add_component(sr_e);
            auto* anim_e = new Animator();
            anim_e->controller = ctrl_e;
            go_e->add_component(anim_e);
            anim_e->ensure_initialized();

            anim::set_layer_weight(anim_e, 1, 0.0f);
            anim::update_one(anim_e, 0.1f);
            const Quaternion q_w0 = go_e->transform()->local_rotation;
            anim::set_layer_weight(anim_e, 1, 1.0f);
            anim::update_one(anim_e, 0.1f);
            const Quaternion q_w1 = go_e->transform()->local_rotation;
            expect(std::memcmp(&q_w0, &q_w1, sizeof(Quaternion)) == 0,
                   "32g: Euler (0,0,90) quaternion is bit-identical between zero-weight fast path and general blending");

            auto* ctrl_q = make_ctrl({c_quat, c_col}, {}, {sm_e0, sm_e1}, {l_e0, l_e1});
            finalize_ctrl(ctrl_q);
            auto* go_q = make_go("root32g-quat", nullptr);
            auto* sr_q = new render::SpriteRenderer();
            go_q->add_component(sr_q);
            auto* anim_q = new Animator();
            anim_q->controller = ctrl_q;
            go_q->add_component(anim_q);
            anim_q->ensure_initialized();

            anim::set_layer_weight(anim_q, 1, 0.0f);
            anim::update_one(anim_q, 0.1f);
            const Quaternion rq_w0 = go_q->transform()->local_rotation;
            anim::set_layer_weight(anim_q, 1, 1.0f);
            anim::update_one(anim_q, 0.1f);
            const Quaternion rq_w1 = go_q->transform()->local_rotation;
            expect(std::memcmp(&rq_w0, &rq_w1, sizeof(Quaternion)) == 0,
                   "32g: raw kTransformRotation (0,0,0.5,0.5) is bit-identical between zero-weight fast path and general blending");

            retire_object(anim_q);
            retire_object(sr_q);
            retire_object(go_q);
            retire_object(ctrl_q);
            retire_object(c_quat);
            retire_object(anim_e);
            retire_object(sr_e);
            retire_object(go_e);
            retire_object(ctrl_e);
            retire_object(c_col);
            retire_object(c_euler);
            retire_object(anim_b);
            retire_object(go_b);
            retire_object(ctrl_b);
            retire_object(bt_b1);
            retire_object(anim_a);
            retire_object(sr_a);
            retire_object(go_a);
            retire_object(ctrl_a);
            retire_object(c_vis);
            retire_object(a_bt);
            retire_object(r_bt);
            retire_object(bt_ctrl);
            retire_object(bt_c5);
            retire_object(bt_c1);
            flush_graveyard();
        }
    }

    // Legacy Animation uses the same sampler and message dispatcher, without an AnimatorController.
    {
        auto* owner = make_go("parent", nullptr);
        auto* child = make_go("child", owner->transform());
        auto* legacy = new Animation();
        owner->add_component(legacy);
        auto d = std::make_shared<anim::ClipData>();
        anim::Binding b;
        b.type_id = 4;
        b.attribute = anim::kTransformPosition;
        b.path = h("child");
        b.curves = 3;
        d->bindings.push_back(b);
        add_streamed_curve(*d, {{0, 0}, {0.75f, 6}}, true);
        add_streamed_curve(*d, {{0, 0}}, true);
        add_streamed_curve(*d, {{0, 0}}, true);
        for (const auto& key : {std::pair{0.5f, "middle"}, std::pair{0.75f, "end"}}) {
            anim::Event ev;
            ev.time = key.first;
            ev.function = key.second;
            ev.message_options = 1;
            d->events.push_back(ev);
        }
        auto* clip = make_clip("slide", 0.75f, false, d);
        clip->legacy = true;
        legacy->add_clip(clip);
        legacy->add_clip(clip);
        legacy->default_clip_id = clip->instance_id;
        auto* s = legacy->state("slide");
        expect(s && s == legacy->default_state() && legacy->states.size() == 1 && !legacy->state("missing"),
               "legacy default and listed clip share a state");
        g_log_target = owner;
        g_event_log.clear();
        const float dt = 1.0f / 480;
        const double saved_time = player::state.time;
        for (int i = 0; i < 240; ++i) {
            if (i > 0) player::state.time += dt;
            anim::update_legacy(dt);
        }
        expect(s->enabled && g_event_log.empty(), "legacy autoplay samples entry before advancing");
        player::state.time += dt;
        anim::update_legacy(dt);
        player::state.time = saved_time;
        expect(g_event_log == std::vector<std::string>{"middle"} && near(child->transform()->local_position.x, 4),
               "legacy slow scaled clock reaches midpoint exactly and samples child");
        auto* clone = fast_object_cast<Animation>(player::instantiate(legacy));
        expect(clone && clone->default_state() != s && !clone->default_state()->enabled,
               "legacy Instantiate returns an independent component and state");
        if (clone) {
            auto* cloned_go = clone->game_object;
            clone->play(clone->default_state(), 0);
            clone->evaluate(0);
            expect(near(cloned_go->transform()->children[0]->local_position.x, 0) &&
                       near(child->transform()->local_position.x, 4), "legacy clone resolves its own child paths");
            player::destroy_immediate(cloned_go);
        }
        legacy->evaluate(0.5f);
        legacy->evaluate(0.5f);
        expect(!s->enabled && g_event_log == std::vector<std::string>{"middle", "end"},
               "legacy Once overshoot dispatches the endpoint exactly once");
        expect(near(child->transform()->local_position.x, 6), "legacy Once overshoot leaves the last key sampled");
        legacy->play(s, 0);
        s->speed = -1;
        s->time = 0.25;
        s->weight = 0;
        legacy->evaluate(0);
        expect(near(child->transform()->local_position.x, 6), "zero weight does not sample during playback");
        legacy->evaluate(0.5f);
        expect(!s->enabled && near(child->transform()->local_position.x, 0),
               "legacy Once reverse overshoot samples the first key even at zero weight");
        s->speed = 1;
        s->wrap_mode = 4;
        legacy->play(s, 0);
        legacy->evaluate(0);
        g_event_log.clear();
        legacy->evaluate(1.125f);
        expect(g_event_log == std::vector<std::string>{"middle", "end", "middle"} &&
                   near(child->transform()->local_position.x, 3), "legacy PingPong reverses at the end key");
        s->wrap_mode = 2;
        s->speed = -1;
        s->time = 0.25;
        g_event_log.clear();
        legacy->evaluate(0.625f);
        expect(g_event_log == std::vector<std::string>{"end", "middle"}, "legacy reverse loop events in order");
        g_log_target = nullptr;
        g_event_log.clear();
        retire_object(clip);
        legacy->evaluate(0.1f);
        expect(!s->enabled && !legacy->state("slide"), "retired legacy clip detaches safely");
        player::destroy_immediate(owner);
        expect(icalls::registered_for_test("UnityEngine.Animation::GetState(System.String)") &&
                   icalls::registered_for_test("UnityEngine.Animation::Play(System.String,UnityEngine.PlayMode)") &&
                   icalls::registered_for_test("UnityEngine.AnimationState::set_normalizedSpeed(System.Single)"),
               "legacy direct managed bindings registered");
    }

    // BlendTree per-parameter length/leaf cache, per-Animator streamed segment cursors, and
    // multi-layer TRS composition (position + quaternion rotation + scale).
    {
        auto make_trs_clip = [](const char* name, float length, float px0, float px1, float sx, float angle_rad) {
            auto d = std::make_shared<anim::ClipData>();
            // Position (3 streamed curves with multiple keys to exercise segment cursors)
            anim::Binding bp;
            bp.path = h("Bone");
            bp.attribute = anim::kTransformPosition;
            bp.type_id = 4;
            bp.first_curve = 0;
            bp.curves = 3;
            d->bindings.push_back(bp);
            add_streamed_curve(*d, {{0.0f, px0}, {length * 0.25f, px0 + (px1 - px0) * 0.25f},
                                    {length * 0.5f, (px0 + px1) * 0.5f},
                                    {length * 0.75f, px0 + (px1 - px0) * 0.75f}, {length, px1}}, true);
            add_streamed_curve(*d, {{0.0f, 0.0f}, {length, 0.0f}}, true);
            add_streamed_curve(*d, {{0.0f, 0.0f}, {length, 0.0f}}, true);
            // Rotation (4 streamed curves, Y-axis quaternion)
            const float sy = std::sin(angle_rad * 0.5f);
            const float cy = std::cos(angle_rad * 0.5f);
            anim::Binding br;
            br.path = h("Bone");
            br.attribute = anim::kTransformRotation;
            br.type_id = 4;
            br.first_curve = 3;
            br.curves = 4;
            d->bindings.push_back(br);
            add_streamed_curve(*d, {{0.0f, 0.0f}, {length, 0.0f}}, true);
            add_streamed_curve(*d, {{0.0f, sy}, {length, sy}}, true);
            add_streamed_curve(*d, {{0.0f, 0.0f}, {length, 0.0f}}, true);
            add_streamed_curve(*d, {{0.0f, cy}, {length, cy}}, true);
            // Scale (3 streamed curves)
            anim::Binding bs;
            bs.path = h("Bone");
            bs.attribute = anim::kTransformScale;
            bs.type_id = 4;
            bs.first_curve = 7;
            bs.curves = 3;
            d->bindings.push_back(bs);
            add_streamed_curve(*d, {{0.0f, sx}, {length, sx}}, true);
            add_streamed_curve(*d, {{0.0f, 1.0f}, {length, 1.0f}}, true);
            add_streamed_curve(*d, {{0.0f, 1.0f}, {length, 1.0f}}, true);
            return make_clip(name, length, true, d);
        };

        auto* c_a = make_trs_clip("bt_a", 1.0f, 0.0f, 10.0f, 1.0f, 0.0f);
        auto* c_b = make_trs_clip("bt_b", 2.0f, 10.0f, 20.0f, 3.0f, 1.5707963f);

        auto cdata = std::make_shared<anim::ControllerData>();
        cdata->parameters.push_back({h("Blend"), anim::kParamFloat, 0.25f, 0, false});
        cdata->parameters.push_back({h("Noise"), anim::kParamFloat, 0.0f, 0, false});
        anim::StateMachine sm;
        anim::State bt_state;
        bt_state.name_hash = h("BlendState");
        bt_state.full_path_hash = h("Base Layer.BlendState");
        bt_state.blend_tree_index = {0};
        bt_state.write_defaults = true;
        anim::BlendTree tree;
        anim::BlendNode root_n;
        root_n.type = anim::kBlend1D;
        root_n.param_x = h("Blend");
        root_n.children = {1, 2};
        root_n.thresholds = {0.0f, 1.0f};
        anim::BlendNode leaf0;
        leaf0.clip_index = 0;
        leaf0.duration = 1.0f;
        anim::BlendNode leaf1;
        leaf1.clip_index = 1;
        leaf1.duration = 1.0f;
        tree.nodes = {root_n, leaf0, leaf1};
        bt_state.blend_trees.push_back(tree);
        sm.states.push_back(bt_state);
        cdata->state_machines.push_back(sm);
        cdata->layers.push_back({0, 0, h("Base Layer"), anim::kLayerOverride, 1.0f, false, std::nullopt});
        cdata->finalize();

        auto* bt_ctrl = new RuntimeAnimatorController(ClassID::AnimatorController);
        bt_ctrl->data = cdata;
        bt_ctrl->clips = {c_a, c_b};

        auto make_agent = [&](const char* name) {
            auto* g = make_go(name, nullptr);
            make_go("Bone", g->transform());
            auto* an = new Animator();
            an->controller = bt_ctrl;
            g->add_component(an);
            return std::pair{g, an};
        };

        auto [g1, a1] = make_agent("BTAgent1");
        auto [g2, a2] = make_agent("BTAgent2");
        Transform* b1 = g1->transform()->children[0];
        Transform* b2 = g2->transform()->children[0];

        // Start a1 at Blend=0.25 (len = 0.75*1 + 0.25*2 = 1.25s) and a2 at Blend=0.0 at a different phase.
        anim::set_float(a1, int32_t(h("Blend")), 0.25f);
        anim::set_float(a2, int32_t(h("Blend")), 0.0f);
        anim::update_one(a1, 0.0f);
        anim::update_one(a2, 0.0f);
        anim::update_one(a2, 0.6f);  // a2 at t=0.6 on clip c_a

        // Mutate unrelated "Noise" every step: BlendTree cache must still hit and keep exact length & TRS!
        for (int i = 1; i <= 5; ++i) {
            anim::set_float(a1, int32_t(h("Noise")), float(i) * 3.5f);
            anim::update_one(a1, 0.125f);  // +0.1 normalized time per step (5 steps -> nt = 0.5)
            anim::update_one(a2, 0.05f);   // a2 advances 0.65 -> 0.85 on shared clip c_a
        }
        // At nt=0.5, Blend=0.25: c_a pos.x=5, c_b pos.x=15 -> 0.75*5 + 0.25*15 = 7.5; scale.x = 0.75*1 + 0.25*3 = 1.5
        expect(near(b1->local_position.x, 7.5f, 1e-3f) && near(b1->local_scale.x, 1.5f, 1e-3f),
               "BlendTree per-param cache keeps exact TRS across unrelated parameter mutations");
        // Verify a2's independent streamed cursor stayed exact at t=0.85 on shared clip c_a -> pos.x = 8.5.
        expect(near(b2->local_position.x, 8.5f, 1e-3f),
               "per-Animator streamed segment cursors stay exact across two Animators sharing a clip at different phases");

        // Now change Blend from 0.25 to 0.75 -> cache must invalidate immediately (len = 0.25*1 + 0.75*2 = 1.75s).
        anim::set_float(a1, int32_t(h("Blend")), 0.75f);
        anim::update_one(a1, 0.0f);
        // Same nt=0.5, Blend=0.75: pos.x = 0.25*5 + 0.75*15 = 12.5; scale.x = 0.25*1 + 0.75*3 = 2.5
        // Quaternion rotation should be normalized with positive y component between 0 and sin(pi/4).
        const Quaternion q1 = b1->local_rotation;
        const float qlen = std::sqrt(q1.x * q1.x + q1.y * q1.y + q1.z * q1.z + q1.w * q1.w);
        expect(near(b1->local_position.x, 12.5f, 1e-3f) && near(b1->local_scale.x, 2.5f, 1e-3f) &&
                   near(qlen, 1.0f, 1e-4f) && q1.y > 0.3f && q1.y < 0.7f,
               "BlendTree cache invalidates immediately when BlendTree parameter changes");

        player::destroy_immediate(g1);
        player::destroy_immediate(g2);
        retire_object(bt_ctrl);
        retire_object(c_a);
        retire_object(c_b);
    }

    // 37. Masked upper-body layer (`ClipData::sample_subset` + cached active bindings) and multi-layer pose cache
    //     (`whole_skip` on unchanged multi-layer pose + immediate invalidation on layer weight or time change).
    {
        auto make_two_bone_clip = [&](const char* name, float hip_x0, float hip_x1, float arm_y0, float arm_y1) {
            auto d = std::make_shared<anim::ClipData>();
            d->start = 0.0f;
            d->stop = 1.0f;
            // Streamed curves [0..2]: Hip position (only arm is in the mask, so hip is excluded on layer 1).
            d->streamed_count = 3;
            d->continuous_streamed_count = 3;
            d->seg_begin = {0, 1, 2, 3};
            d->segs = {
                {0.0f, 0.0f, 0.0f, hip_x1 - hip_x0, hip_x0},
                {0.0f, 0.0f, 0.0f, 0.0f, 0.0f},
                {0.0f, 0.0f, 0.0f, 0.0f, 0.0f},
            };
            // Dense curves [3..5]: Arm position (2 frames at 1 Hz: linear from arm_y0 to arm_y1).
            d->dense_count = 3;
            d->dense_frames = 2;
            d->dense_rate = 1.0f;
            d->dense_begin = 0.0f;
            d->dense = {0.0f, arm_y0, 0.0f, 0.0f, arm_y1, 0.0f};
            // Constant curves [6..9]: Arm rotation identity.
            d->constants = {0.0f, 0.0f, 0.0f, 1.0f};

            anim::Binding b_hip;
            b_hip.path = h("Hip");
            b_hip.type_id = 4;
            b_hip.attribute = anim::kTransformPosition;
            b_hip.first_curve = 0;
            b_hip.curves = 3;

            anim::Binding b_arm_pos;
            b_arm_pos.path = h("Arm");
            b_arm_pos.type_id = 4;
            b_arm_pos.attribute = anim::kTransformPosition;
            b_arm_pos.first_curve = 3;
            b_arm_pos.curves = 3;

            anim::Binding b_arm_rot;
            b_arm_rot.path = h("Arm");
            b_arm_rot.type_id = 4;
            b_arm_rot.attribute = anim::kTransformRotation;
            b_arm_rot.first_curve = 6;
            b_arm_rot.curves = 4;

            d->bindings = {b_hip, b_arm_pos, b_arm_rot};
            return make_clip(name, 1.0f, true, d);
        };

        AnimationClip* c_base = make_two_bone_clip("MaskBase", 1.0f, 5.0f, 10.0f, 10.0f);
        AnimationClip* c_upper = make_two_bone_clip("MaskUpper", 99.0f, 99.0f, 20.0f, 30.0f);

        anim::StateMachine m0;
        m0.states = {state("Base", 0)};
        anim::StateMachine m1;
        m1.states = {state("Upper", 1)};

        anim::Layer l0;
        l0.state_machine = 0;
        l0.default_weight = 1.0f;
        anim::Layer l1;
        l1.state_machine = 1;
        l1.default_weight = 1.0f;
        l1.blending = anim::kLayerOverride;
        l1.skeleton_mask = std::vector<uint32_t>{h("Arm")};

        RuntimeAnimatorController* mctrl = make_ctrl({c_base, c_upper}, {}, {m0, m1}, {l0, l1});
        auto* root_go = make_go("MaskAgent", nullptr);
        auto* hip_go = make_go("Hip", root_go->transform());
        auto* arm_go = make_go("Arm", root_go->transform());
        auto* ma = new Animator();
        ma->controller = mctrl;
        root_go->add_component(ma);

        // Advance to t=0.5s: Base drives Hip.x=3.0 (Arm excluded from Upper mask -> Hip stays 3.0),
        // Upper masked layer drives Arm.y=25.0 (dense curve subset).
        anim::update_one(ma, 0.5f);
        expect(near(hip_go->transform()->local_position.x, 3.0f, 1e-3f) &&
                   near(arm_go->transform()->local_position.y, 25.0f, 1e-3f),
               "masked layer sample_subset applies enabled Arm curve and preserves excluded Hip curve");

        // Repeat with dt=0 -> must hit multi-layer pose cache and whole_skip without disturbing pose.
        const uint64_t skips_before = anim::skip_write_stats().whole_skipped_animators;
        anim::update_one(ma, 0.0f);
        expect(anim::skip_write_stats().whole_skipped_animators > skips_before &&
                   near(hip_go->transform()->local_position.x, 3.0f, 1e-3f) &&
                   near(arm_go->transform()->local_position.y, 25.0f, 1e-3f),
               "multi-layer pose cache triggers whole_skip on unchanged dt=0 evaluation");

        // Change layer 1 weight to 0.5 -> must invalidate multi-layer pose cache immediately:
        // Arm.y blends halfway between Base (10.0) and Upper (25.0) = 17.5.
        anim::set_layer_weight(ma, 1, 0.5f);
        anim::update_one(ma, 0.0f);
        expect(near(hip_go->transform()->local_position.x, 3.0f, 1e-3f) &&
                   near(arm_go->transform()->local_position.y, 17.5f, 1e-3f),
               "multi-layer pose cache invalidates immediately on layer weight change");

        // Advance time by +0.25s (t=0.75s): Hip.x = 4.0, Upper Arm.y = 27.5 -> blended 0.5*(10+27.5) = 18.75.
        anim::update_one(ma, 0.25f);
        expect(near(hip_go->transform()->local_position.x, 4.0f, 1e-3f) &&
                   near(arm_go->transform()->local_position.y, 18.75f, 1e-3f),
               "multi-layer pose cache invalidates immediately on time advance");

        player::destroy_immediate(root_go);
        retire_object(mctrl);
        retire_object(c_base);
        retire_object(c_upper);
    }

    // AnimWriteDomain::Material unchanged-write skipping and external invalidation:
    // - Unchanged Kind::Material Animator hits whole_skip without writing slots;
    // - External Renderer::clear_property_block(), Renderer::edit_property_block(), Material.SetFloat,
    //   and Renderer::set_shared_material() immediately invalidate AnimWriteDomain::Material so the next
    //   Animator evaluation restores the animated values cleanly (100% Unity semantics);
    // - Unrelated SpriteRenderer (not Kind::Material-bound) mutating its property block does NOT bump
    //   AnimWriteDomain::Material.
    {
        const int32_t fade_id = render::property_id("_Fade");
        const int32_t color_id = render::property_id("_Tint");

        auto* mat = new render::Material();
        mat->props.set_float(fade_id, 0.35f);  // initially matches clip value to test no-MPB-yet invalidation
        const float init_tint[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        mat->props.set_vector(color_id, init_tint);

        auto d = std::make_shared<anim::ClipData>();
        d->constants = {0.35f, 0.25f};
        anim::Binding bf;
        bf.path = h("fx");
        bf.type_id = int32_t(ClassID::SpriteRenderer);
        bf.custom_type = anim::kCustomRendererMaterial;
        bf.attribute = (8u << 28) | (h("_Fade") & 0x0fffffffu);
        bf.first_curve = 0;
        bf.curves = 1;
        anim::Binding ba;
        ba.path = h("fx");
        ba.type_id = int32_t(ClassID::SpriteRenderer);
        ba.custom_type = anim::kCustomRendererMaterial;
        ba.attribute = (3u << 28) | (h("_Tint") & 0x0fffffffu);
        ba.first_curve = 1;
        ba.curves = 1;
        d->bindings = {bf, ba};

        AnimationClip* mclip = make_clip("MatSkip", 1.0f, true, d);
        anim::StateMachine msm;
        msm.states = {state("Hold", 0)};
        auto* mctrl = make_ctrl({mclip}, {}, {msm}, {anim::Layer{}});

        GameObject* mroot = make_go("matskip_root", nullptr);
        GameObject* mfx = make_go("fx", mroot->transform());
        auto* sr = new render::SpriteRenderer();
        sr->push_shared_material(mat);
        mfx->add_component(sr);
        auto* ma = new Animator();
        mroot->add_component(ma);
        ma->controller = mctrl;
        ma->ensure_initialized();

        // First evaluation writes _Tint.a=0.25 into MPB and observes _Fade==0.35 from material.
        anim::update_one(ma, 0.0f);
        auto read_fade = [&]() -> float {
            if (const auto* pb = sr->property_block_if_any())
                if (const auto* pv = pb->find(fade_id)) return pv->as_float();
            if (auto* m = sr->active_material(0))
                if (const auto* pv = m->props.find(fade_id)) return pv->as_float();
            return -1.0f;
        };
        auto read_tint_a = [&]() -> float {
            if (const auto* pb = sr->property_block_if_any())
                if (const auto* pv = pb->find(color_id)) return pv->vec_component(3);
            if (auto* m = sr->active_material(0))
                if (const auto* pv = m->props.find(color_id)) return pv->vec_component(3);
            return -1.0f;
        };
        expect(near(read_fade(), 0.35f) && near(read_tint_a(), 0.25f),
               "Material domain: initial evaluation applies float and color-channel curves");

        // Second evaluation with dt=0 must hit whole_skip with 0 written slots.
        anim::reset_skip_write_stats();
        anim::update_one(ma, 0.0f);
        auto st1 = anim::skip_write_stats();
        expect(st1.whole_skipped_animators == 1 && st1.slot_written == 0,
               "Material domain: unchanged Kind::Material Animator hits whole_skip with 0 writes");

        // Unrelated Renderer (even with anim_bound=true from non-Material animation) editing its MPB
        // must NOT bump AnimWriteDomain::Material.
        auto* unrelated_sr = new render::SpriteRenderer();
        unrelated_sr->anim_bound = true;
        const uint64_t mat_ep_before = anim_write_epoch(AnimWriteDomain::Material);
        unrelated_sr->edit_property_block().set_float(fade_id, 0.9f);
        unrelated_sr->clear_property_block();
        expect(anim_write_epoch(AnimWriteDomain::Material) == mat_ep_before,
               "Material domain: unrelated Renderer MPB edits do not bump AnimWriteDomain::Material");
        delete unrelated_sr;

        // External SetPropertyBlock(null) / clear_property_block() must invalidate skip and restore _Tint.a=0.25.
        sr->clear_property_block();
        expect(near(read_tint_a(), 1.0f), "Material domain: clear_property_block reverts _Tint.a to material default");
        anim::update_one(ma, 0.0f);
        expect(near(read_tint_a(), 0.25f),
               "Material domain: next Animator tick restores _Tint.a after clear_property_block");

        // External MPB overwrite must invalidate skip and restore _Fade=0.35.
        sr->edit_property_block().set_float(fade_id, 0.99f);
        anim::update_one(ma, 0.0f);
        expect(near(read_fade(), 0.35f),
               "Material domain: next Animator tick restores _Fade after external MPB write");

        // External Material.SetFloat when _Fade had no MPB override (fell back to Material::props):
        // clear MPB, let Animator settle with _Fade matching Material::props (0.35), then mutate Material::props.
        sr->clear_property_block();
        anim::update_one(ma, 0.0f);  // settles: _Fade not in MPB (matches mat 0.35), _Tint in MPB (0.25)
        auto set_mat_float = reinterpret_cast<void (*)(intptr_t, int32_t, float)>(
            icalls::registered_for_test("UnityEngine.Material::SetFloatImpl_Injected(System.IntPtr,System.Int32,System.Single)"));
        expect(set_mat_float != nullptr, "Material domain: Material.SetFloatImpl icall registered");
        if (set_mat_float) {
            set_mat_float(reinterpret_cast<intptr_t>(mat), fade_id, 0.88f);
            expect(near(read_fade(), 0.88f), "Material domain: external Material.SetFloat updates fallback value");
            anim::update_one(ma, 0.0f);
            expect(near(read_fade(), 0.35f),
                   "Material domain: next Animator tick overrides _Fade into MPB after Material.SetFloat");
        }

        // External Renderer::set_shared_material() swap must also invalidate skip cleanly.
        sr->clear_property_block();
        auto* mat2 = new render::Material();
        mat2->props.set_float(fade_id, 0.77f);
        mat2->props.set_vector(color_id, init_tint);
        sr->set_shared_material(0, mat2);
        anim::update_one(ma, 0.0f);
        expect(near(read_fade(), 0.35f) && near(read_tint_a(), 0.25f),
               "Material domain: next Animator tick re-applies curves after sharedMaterial swap");

        player::destroy_immediate(mroot);
        retire_object(mctrl);
        retire_object(mclip);
        retire_object(mat);
        retire_object(mat2);
    }

    // Regression tests for AnimWriteDomain::Material edge cases (PR #930 review):
    // 1. Kind::MaterialRef swapping material mid-evaluation (after an earlier Kind::Material slot) must
    //    not suppress re-applying the animated property onto the new material on the next evaluation.
    {
        const int32_t fade_id = render::property_id("_Fade");
        auto* mat_a = new render::Material();
        mat_a->props.set_float(fade_id, 0.35f);
        auto* mat_b = new render::Material();
        mat_b->props.set_float(fade_id, 0.95f);

        auto d = std::make_shared<anim::ClipData>();
        // Slot 0: Kind::Material constant 0.35 (matches mat_a, so frame 0 creates no MPB).
        // Slot 1: Kind::MaterialRef swaps sharedMaterial[0] from mat_a (t=0) to mat_b (t>=0.5).
        d->constants = {0.35f};
        add_streamed_curve(*d, {{0.0f, 0.0f}, {0.5f, 1.0f}}, false);
        d->pptrs.resize(2);
        d->pptr_ids = {mat_a->instance_id, mat_b->instance_id};
        d->pptr_resolved = {1, 1};

        anim::Binding b_mat;
        b_mat.path = h("fx");
        b_mat.type_id = int32_t(ClassID::SpriteRenderer);
        b_mat.custom_type = anim::kCustomRendererMaterial;
        b_mat.attribute = (8u << 28) | (h("_Fade") & 0x0fffffffu);
        b_mat.first_curve = 1;  // constant curve (streamed=1, dense=0, constant index 0 => slot 1)
        b_mat.curves = 1;

        anim::Binding b_ref;
        b_ref.path = h("fx");
        b_ref.type_id = int32_t(ClassID::SpriteRenderer);
        b_ref.custom_type = anim::kCustomRenderer;
        b_ref.attribute = 0;  // sharedMaterial[0]
        b_ref.first_curve = 0;  // streamed curve 0
        b_ref.curves = 1;
        b_ref.is_pptr = true;
        d->bindings = {b_mat, b_ref};

        AnimationClip* clip = make_clip("MatSwapMidEval", 1.0f, false, d);
        anim::StateMachine sm;
        sm.states = {state("Swap", 0)};
        auto* c = make_ctrl({clip}, {}, {sm}, {anim::Layer{}});
        GameObject* root_go = make_go("matswap_root", nullptr);
        GameObject* fx_go = make_go("fx", root_go->transform());
        auto* sr = new render::SpriteRenderer();
        sr->push_shared_material(mat_a);
        fx_go->add_component(sr);
        auto* anim_c = new Animator();
        root_go->add_component(anim_c);
        anim_c->controller = c;
        anim_c->ensure_initialized();

        auto read_fade = [&]() -> float {
            if (const auto* pb = sr->property_block_if_any())
                if (const auto* pv = pb->find(fade_id)) return pv->as_float();
            if (auto* m = sr->active_material(0))
                if (const auto* pv = m->props.find(fade_id)) return pv->as_float();
            return -1.0f;
        };

        // t=0: mat_a is active, _Fade==0.35 matches mat_a (no MPB).
        anim::update_one(anim_c, 0.0f);
        expect(sr->active_material(0) == mat_a && near(read_fade(), 0.35f),
               "MaterialRef mid-eval: t=0 keeps mat_a and _Fade=0.35");
        // t=0.6: Slot 0 runs first (still sees mat_a==0.35), then Slot 1 swaps to mat_b (0.95).
        anim::update_one(anim_c, 0.6f);
        expect(sr->active_material(0) == mat_b,
               "MaterialRef mid-eval: t=0.6 swaps sharedMaterial to mat_b");
        // Next tick (same pose, dt=0): must NOT skip Slot 0; must write _Fade=0.35 over mat_b's 0.95.
        anim::update_one(anim_c, 0.0f);
        expect(near(read_fade(), 0.35f),
               "MaterialRef mid-eval: next tick restores _Fade=0.35 on swapped mat_b (not 0.95)");

        player::destroy_immediate(root_go);
        retire_object(c);
        retire_object(clip);
        retire_object(mat_a);
        retire_object(mat_b);
    }

    // 2. Retiring an instanced material (both single retire and batch forget_materials) falls back to the
    //    shared material and marks it anim_bound so subsequent Material.SetFloat invalidates the cache.
    {
        const int32_t fade_id = render::property_id("_Fade");
        auto set_mat_float = reinterpret_cast<void (*)(intptr_t, int32_t, float)>(
            icalls::registered_for_test("UnityEngine.Material::SetFloatImpl_Injected(System.IntPtr,System.Int32,System.Single)"));

        for (int mode = 0; mode < 2; ++mode) {
            auto* shared = new render::Material();
            shared->props.set_float(fade_id, 0.35f);
            auto* inst = new render::Material();
            inst->props.set_float(fade_id, 0.35f);

            auto d = std::make_shared<anim::ClipData>();
            d->constants = {0.35f};
            anim::Binding bf;
            bf.path = h("fx");
            bf.type_id = int32_t(ClassID::SpriteRenderer);
            bf.custom_type = anim::kCustomRendererMaterial;
            bf.attribute = (8u << 28) | (h("_Fade") & 0x0fffffffu);
            bf.first_curve = 0;
            bf.curves = 1;
            d->bindings = {bf};

            AnimationClip* clip = make_clip("InstFallback", 1.0f, true, d);
            anim::StateMachine sm;
            sm.states = {state("Hold", 0)};
            auto* c = make_ctrl({clip}, {}, {sm}, {anim::Layer{}});
            GameObject* root_go = make_go("instfb_root", nullptr);
            GameObject* fx_go = make_go("fx", root_go->transform());
            auto* sr = new render::SpriteRenderer();
            sr->push_shared_material(shared);
            sr->set_material(0, inst);  // instanced material active before bind
            fx_go->add_component(sr);
            auto* anim_c = new Animator();
            root_go->add_component(anim_c);
            anim_c->controller = c;
            anim_c->ensure_initialized();

            anim::update_one(anim_c, 0.0f);
            // Retire instanced material: single path (mode 0) vs batch forget_materials path (mode 1).
            if (mode == 0) {
                retire_object(inst);
            } else {
                std::vector<const render::Material*> batch{inst};
                sr->forget_materials(batch);
                retire_object(inst);
            }
            expect(sr->active_material(0) == shared,
                   mode == 0 ? "Instanced retire (single): Renderer falls back to shared material"
                             : "Instanced retire (batch): Renderer falls back to shared material");

            // Settle Animator on fallback shared material (still 0.35 -> no MPB).
            anim::update_one(anim_c, 0.0f);
            // Now mutate fallback shared material externally via Material.SetFloat -> must bump epoch & restore 0.35.
            if (set_mat_float) set_mat_float(reinterpret_cast<intptr_t>(shared), fade_id, 0.88f);
            anim::update_one(anim_c, 0.0f);
            const auto* pb = sr->property_block_if_any();
            const auto* pv = pb ? pb->find(fade_id) : nullptr;
            expect(pv && near(pv->as_float(), 0.35f),
                   mode == 0 ? "Instanced retire (single): Material.SetFloat on fallback shared restores _Fade=0.35"
                             : "Instanced retire (batch): Material.SetFloat on fallback shared restores _Fade=0.35");

            player::destroy_immediate(root_go);
            retire_object(c);
            retire_object(clip);
            retire_object(shared);
        }
    }

    // 3. Scalar (comp = -1) and vector component (comp = 3) on the same Material property alias:
    //    changing scalar followed by constant alpha must keep alpha at 0.25 (not overwritten by scalar 0.77).
    {
        const int32_t prop_id = render::property_id("_MixProp");
        auto* mat = new render::Material();
        const float init_v[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        mat->props.set_vector(prop_id, init_v);

        auto d = std::make_shared<anim::ClipData>();
        add_streamed_curve(*d, {{0.0f, 0.10f}, {1.0f, 0.77f}}, true);
        d->constants = {0.25f};

        anim::Binding b_scalar;
        b_scalar.path = h("fx");
        b_scalar.type_id = int32_t(ClassID::SpriteRenderer);
        b_scalar.custom_type = anim::kCustomRendererMaterial;
        b_scalar.attribute = (8u << 28) | (h("_MixProp") & 0x0fffffffu);
        b_scalar.first_curve = 0;  // streamed curve
        b_scalar.curves = 1;

        anim::Binding b_alpha;
        b_alpha.path = h("fx");
        b_alpha.type_id = int32_t(ClassID::SpriteRenderer);
        b_alpha.custom_type = anim::kCustomRendererMaterial;
        b_alpha.attribute = (3u << 28) | (h("_MixProp") & 0x0fffffffu);
        b_alpha.first_curve = 1;  // constant curve 0.25
        b_alpha.curves = 1;
        d->bindings = {b_scalar, b_alpha};

        AnimationClip* clip = make_clip("ScalarVecAlias", 1.0f, false, d);
        anim::StateMachine sm;
        sm.states = {state("Run", 0)};
        auto* c = make_ctrl({clip}, {}, {sm}, {anim::Layer{}});
        GameObject* root_go = make_go("sv_alias_root", nullptr);
        GameObject* fx_go = make_go("fx", root_go->transform());
        auto* sr = new render::SpriteRenderer();
        sr->push_shared_material(mat);
        fx_go->add_component(sr);
        auto* anim_c = new Animator();
        root_go->add_component(anim_c);
        anim_c->controller = c;
        anim_c->ensure_initialized();

        anim::update_one(anim_c, 0.0f);
        anim::update_one(anim_c, 1.0f);
        const auto* pb = sr->property_block_if_any();
        const auto* pv = pb ? pb->find(prop_id) : nullptr;
        expect(pv && near(pv->vec_component(0), 0.77f, 1e-3f) && near(pv->vec_component(3), 0.25f, 1e-3f),
               "Material scalar+vector alias: changing scalar (0.77) does not clobber constant alpha (0.25)");

        player::destroy_immediate(root_go);
        retire_object(c);
        retire_object(clip);
        retire_object(mat);
    }

    // 4. Graphics.BlitMultiTap mutating _BlurOffsets on an Animator-bound Material must invalidate
    //    AnimWriteDomain::Material so the next Animator tick restores _BlurOffsets.x=0.35 (not 0.90).
    {
        struct MinimalDevice final : gfx::Device {
            std::unique_ptr<gfx::Texture> create_texture(const gfx::TextureDesc&, const void*, size_t) override { return nullptr; }
            void update_texture(gfx::Texture*, int, const void*, size_t) override {}
            void generate_mips(gfx::Texture*) override {}
            std::unique_ptr<gfx::Buffer> create_buffer(gfx::BufferKind, size_t, const void*, gfx::BufferUsage) override { return nullptr; }
            bool update_buffer(gfx::Buffer*, const void*, size_t) override { return false; }
            bool write_buffer(gfx::Buffer*, size_t, const void*, size_t) override { return false; }
            uint64_t insert_fence() override { return 1; }
            bool fence_done(uint64_t) override { return true; }
            std::unique_ptr<gfx::Program> create_program(gfx::Stage, const void*, size_t, const gfx::ProgramLayout*) override { return nullptr; }
            void set_render_target(gfx::Texture*, gfx::Texture*) override {}
            void target_size(int& w, int& h) const override { w = 64; h = 64; }
            void set_viewport(const gfx::Viewport&) override {}
            void set_scissor(const gfx::Viewport&) override {}
            void set_constants(gfx::Stage, int, const void*, size_t) override {}
            void set_texture(gfx::Stage, int, gfx::Texture*) override {}
            void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
            void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
            void draw(const gfx::DrawCall&) override {}
            void backbuffer_size(int& w, int& h) const override { w = 64; h = 64; }
            void resize(int, int) override {}
            void present(int) override {}
            bool pump_events() override { return true; }
            bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
            void copy_texture(gfx::Texture*, gfx::Texture*) override {}
        };
        MinimalDevice dev;
        render::set_device_for_test(&dev);

        const int32_t blur_id = render::property_id("_BlurOffsets");
        auto* sh = new render::Shader();
        sh->data = std::make_shared<render::ShaderData>();
        auto* mat = new render::Material();
        mat->shader = sh;
        const float init_bo[4] = {0.35f, 0.0f, 0.0f, 0.0f};
        mat->props.set_vector(blur_id, init_bo);

        auto d = std::make_shared<anim::ClipData>();
        d->constants = {0.35f};
        anim::Binding bb;
        bb.path = h("fx");
        bb.type_id = int32_t(ClassID::SpriteRenderer);
        bb.custom_type = anim::kCustomRendererMaterial;
        bb.attribute = (0u << 28) | (h("_BlurOffsets") & 0x0fffffffu);
        bb.first_curve = 0;
        bb.curves = 1;
        d->bindings = {bb};

        AnimationClip* clip = make_clip("BlurAnim", 1.0f, true, d);
        anim::StateMachine sm;
        sm.states = {state("Hold", 0)};
        auto* c = make_ctrl({clip}, {}, {sm}, {anim::Layer{}});
        GameObject* root_go = make_go("blur_root", nullptr);
        GameObject* fx_go = make_go("fx", root_go->transform());
        auto* sr = new render::SpriteRenderer();
        sr->push_shared_material(mat);
        fx_go->add_component(sr);
        auto* anim_c = new Animator();
        root_go->add_component(anim_c);
        anim_c->controller = c;
        anim_c->ensure_initialized();

        // Settle Animator (_BlurOffsets.x == 0.35 matches mat -> no MPB yet).
        anim::update_one(anim_c, 0.0f);
        const Vector2 tap[1] = {{0.90f, 0.0f}};
        render::blit_multi_tap(nullptr, nullptr, mat, tap, 1);
        expect(near(mat->props.find(blur_id)->vec_component(0), 0.90f),
               "BlitMultiTap invalidation: BlitMultiTap updates _BlurOffsets.x to 0.90");
        anim::update_one(anim_c, 0.0f);
        const auto* pb = sr->property_block_if_any();
        const auto* pv = pb ? pb->find(blur_id) : nullptr;
        expect(pv && near(pv->vec_component(0), 0.35f),
               "BlitMultiTap invalidation: next Animator tick restores _BlurOffsets.x=0.35 (not 0.90)");

        render::set_device_for_test(nullptr);
        player::destroy_immediate(root_go);
        retire_object(c);
        retire_object(clip);
        retire_object(mat);
        retire_object(sh);
    }

    // StreamedCursor interval cache exactness + write_eps zero-drift slow-motion skip.
    {
        auto d = std::make_shared<anim::ClipData>();
        // Linear X from 0 -> 1 over [0, 1], Y constant 2, Z constant 3 (multi-segment streamed curves).
        add_streamed_curve(*d, {{0.0f, 0.0f}, {0.5f, 0.5f}, {1.0f, 1.0f}}, true);
        add_streamed_curve(*d, {{0.0f, 2.0f}, {1.0f, 2.0f}}, true);
        add_streamed_curve(*d, {{0.0f, 3.0f}, {1.0f, 3.0f}}, true);
        anim::Binding bp;
        bp.path = h("bone");
        bp.type_id = 4;
        bp.attribute = anim::kTransformPosition;
        bp.first_curve = 0;
        bp.curves = 3;
        d->bindings = {bp};

        // 1. StreamedCursor active interval cache matches fresh uncached sampling bit-for-bit across
        //    tiny forward steps, segment boundary crossings, and backward seeks.
        anim::ClipData::StreamedCursor cur;
        float cached_out[6] = {}, fresh_out[6] = {};
        bool cursor_exact = true;
        const float ts[] = {0.01f, 0.011f, 0.012f, 0.499f, 0.5f, 0.501f, 0.999f, 0.25f, 0.251f};
        for (float tv : ts) {
            anim::ClipData::StreamedCursor fresh;
            d->sample_dynamic(tv, cached_out, &cur);
            d->sample_dynamic(tv, fresh_out, &fresh);
            if (std::memcmp(cached_out, fresh_out, 3 * sizeof(float)) != 0) {
                cursor_exact = false;
                break;
            }
        }
        expect(cursor_exact, "StreamedCursor active-interval cache matches fresh sampling bit-for-bit");

        // 2. write_eps skips sub-epsilon Transform writes without accumulating drift across 100 tiny steps.
        AnimationClip* clip = make_clip("SlowMoClip", 1.0f, false, d);
        anim::StateMachine sm;
        sm.states = {state("Move", 0)};
        auto* c = make_ctrl({clip}, {}, {sm}, {anim::Layer{}});
        GameObject* root_go = make_go("slow_root", nullptr);
        GameObject* bone_go = make_go("bone", root_go->transform());
        auto* anim_c = new Animator();
        root_go->add_component(anim_c);
        anim_c->controller = c;
        anim_c->ensure_initialized();

        anim::set_write_eps_for_test(1e-3f);
        anim::reset_skip_write_stats();
        anim::update_one(anim_c, 0.0f);  // t=0 -> x=0 (initial write)
        const uint64_t tver0 = transform_change_generation();
        for (int i = 0; i < 100; ++i) anim::update_one(anim_c, 0.0002f);  // 100 steps of 2e-4 -> total 0.02
        const auto stats = anim::skip_write_stats();
        const float final_x = bone_go->transform()->local_position.x;
        const uint64_t writes_delta = transform_change_generation() - tver0;
        anim::set_write_eps_for_test(-1.0f);
        expect(stats.slot_skipped >= 70 && writes_delta > 0 && writes_delta <= 25 &&
                   std::fabs(final_x - 0.02f) <= 1.05e-3f,
               "write_eps skips sub-epsilon slow-mo Transform writes without accumulating drift");

        player::destroy_immediate(root_go);
        retire_object(c);
        retire_object(clip);
    }

    // Dangling Animator state parameter lookups (speed_param, time_param, cycle_offset_param) must fall back to
    // Unity's defaults (1.0f speed multiplier, normal playback advancement, authored cycle_offset) rather than 0.0f,
    // across both unfinalized and finalize()'d controllers and both single-clip fast path and gather() paths.
    for (int do_finalize = 0; do_finalize <= 1; ++do_finalize) {
        auto ramp_data = std::make_shared<anim::ClipData>();
        {
            anim::Binding b;
            b.path = h("body");
            b.type_id = 4;
            b.attribute = anim::kTransformPosition;
            b.curves = 3;
            b.first_curve = 0;
            ramp_data->bindings.push_back(b);
            add_streamed_curve(*ramp_data, {{0.0f, 0.0f}, {1.0f, 1.0f}}, true);
            add_streamed_curve(*ramp_data, {{0.0f, 0.0f}}, false);
            add_streamed_curve(*ramp_data, {{0.0f, 0.0f}}, false);
        }
        AnimationClip* ramp = make_clip("DanglingRamp", 1.0f, true, ramp_data);
        AnimationClip* ev_only = event_clip("DanglingEvOnly", 1.0f, true, {{0.3f, "EvHit"}});

        anim::StateMachine sm;
        // 0: SpeedMissing (dangling speed_param, authored speed = 2.0) -> speedMultiplier = 1.0, length = 0.5
        anim::State s_speed_missing = state("SpeedMissing", 0);
        s_speed_missing.speed = 2.0f;
        s_speed_missing.speed_param = h("DeletedSpeedParam");

        // 1: SpeedValid (valid speed_param = 0.0 then 2.5)
        anim::State s_speed_valid = state("SpeedValid", 0);
        s_speed_valid.speed = 1.0f;
        s_speed_valid.speed_param = h("SpeedScale");

        // 2: TimeMissing (dangling time_param) -> falls through to normal playback advancement
        anim::State s_time_missing = state("TimeMissing", 0);
        s_time_missing.time_param = h("DeletedTimeParam");

        // 3: TimeValid (valid time_param = 0.4)
        anim::State s_time_valid = state("TimeValid", 0);
        s_time_valid.time_param = h("MotionTime");

        // 4: CycleMissing (dangling cycle_offset_param, authored cycle_offset = 0.25)
        anim::State s_cycle_missing = state("CycleMissing", 0);
        s_cycle_missing.cycle_offset = 0.25f;
        s_cycle_missing.cycle_offset_param = h("DeletedCycleParam");

        // 5: CycleValid (valid cycle_offset_param overrides authored 0.25)
        anim::State s_cycle_valid = state("CycleValid", 0);
        s_cycle_valid.cycle_offset = 0.25f;
        s_cycle_valid.cycle_offset_param = h("CycleOff");

        // 6: CycleMissingEvOnly (empty bindings clip with event at 0.3, authored cycle_offset = 0.25, dangling param)
        anim::State s_cycle_ev = state("CycleMissingEvOnly", 1);
        s_cycle_ev.cycle_offset = 0.25f;
        s_cycle_ev.cycle_offset_param = h("DeletedCycleParam");

        sm.states = {s_speed_missing, s_speed_valid, s_time_missing, s_time_valid,
                     s_cycle_missing, s_cycle_valid, s_cycle_ev};

        anim::StateMachine sm_upper;
        sm_upper.states = {state("UpperIdle", 1)};
        anim::Layer base_l, upper_l;
        base_l.state_machine = 0;
        upper_l.state_machine = 1;
        upper_l.default_weight = 0.0f;  // 0 tests single-clip fast path; >0 tests gather() path

        auto* dc = new RuntimeAnimatorController(ClassID::AnimatorController);
        dc->clips = {ramp, ev_only};
        auto d = std::make_shared<anim::ControllerData>();
        d->parameters = {{h("SpeedScale"), anim::kParamFloat, 0.0f},
                         {h("MotionTime"), anim::kParamFloat, 0.4f},
                         {h("CycleOff"), anim::kParamFloat, 0.6f}};
        d->state_machines = {sm, sm_upper};
        d->layers = {base_l, upper_l};
        if (do_finalize) d->finalize();
        dc->data = std::move(d);

        GameObject* go = make_go("dangling_root", nullptr);
        Transform* btr = make_go("body", go->transform())->transform();
        auto* da = new Animator();
        go->add_component(da);
        da->controller = dc;
        da->ensure_initialized();

        // 1. Dangling speed_param: speedMultiplier == 1.0, finite length, playback advances normally.
        anim::StateInfo si;
        anim::play(da, int32_t(h("SpeedMissing")), 0, 0.0f, false);
        anim::update_one(da, 0.0f);  // hold_entry frame
        anim::update_one(da, 0.1f);  // advances by 0.1 * |2.0| * 1.0 / 1.0 = 0.2
        expect(anim::state_info(da, 0, false, &si) && near(si.speed_multiplier, 1.0f) && near(si.length, 0.5f) &&
                   near(si.normalized_time, 0.2f) && near(btr->local_position.x, 0.2f),
               do_finalize ? "dangling speed_param (finalized): speedMultiplier=1, length=0.5, playback advances"
                           : "dangling speed_param (unfinalized): speedMultiplier=1, length=0.5, playback advances");

        // 2. Valid speed_param: 0.0 freezes playback (inf length), 2.5 advances at 2.5x.
        anim::play(da, int32_t(h("SpeedValid")), 0, 0.0f, false);
        anim::update_one(da, 0.0f);
        anim::update_one(da, 0.1f);
        expect(anim::state_info(da, 0, false, &si) && near(si.speed_multiplier, 0.0f) && std::isinf(si.length) &&
                   near(si.normalized_time, 0.0f),
               do_finalize ? "valid speed_param=0 (finalized): freezes playback"
                           : "valid speed_param=0 (unfinalized): freezes playback");
        anim::set_float(da, int32_t(h("SpeedScale")), 2.5f);
        anim::update_one(da, 0.1f);
        expect(anim::state_info(da, 0, false, &si) && near(si.speed_multiplier, 2.5f) && near(si.length, 0.4f) &&
                   near(si.normalized_time, 0.25f) && near(btr->local_position.x, 0.25f),
               do_finalize ? "valid speed_param=2.5 (finalized): scales playback and length"
                           : "valid speed_param=2.5 (unfinalized): scales playback and length");

        // 3. Dangling time_param: falls through to normal playback advancement instead of freezing at 0.
        anim::play(da, int32_t(h("TimeMissing")), 0, 0.0f, false);
        anim::update_one(da, 0.0f);
        anim::update_one(da, 0.15f);
        expect(anim::state_info(da, 0, false, &si) && near(si.normalized_time, 0.15f) &&
                   near(btr->local_position.x, 0.15f),
               do_finalize ? "dangling time_param (finalized): playback advances normally"
                           : "dangling time_param (unfinalized): playback advances normally");

        // 4. Valid time_param: still drives state time from the parameter.
        anim::play(da, int32_t(h("TimeValid")), 0, 0.0f, false);
        anim::update_one(da, 0.15f);
        expect(anim::state_info(da, 0, false, &si) && near(si.normalized_time, 0.4f) &&
                   near(btr->local_position.x, 0.4f),
               do_finalize ? "valid time_param (finalized): drives time from parameter"
                           : "valid time_param (unfinalized): drives time from parameter");

        // 5. Dangling cycle_offset_param: preserves authored cycle_offset (0.25) on both fast path and gather() path.
        anim::play(da, int32_t(h("CycleMissing")), 0, 0.0f, false);
        anim::update_one(da, 0.0f);
        anim::update_one(da, 0.1f);
        expect(near(btr->local_position.x, 0.35f),
               do_finalize ? "dangling cycle_offset_param (finalized, fast path): preserves authored cycle_offset"
                           : "dangling cycle_offset_param (unfinalized, fast path): preserves authored cycle_offset");
        anim::set_layer_weight(da, 1, 0.5f);  // activate upper layer to exercise gather() path
        anim::update_one(da, 0.1f);
        expect(near(btr->local_position.x, 0.45f),
               do_finalize ? "dangling cycle_offset_param (finalized, gather path): preserves authored cycle_offset"
                           : "dangling cycle_offset_param (unfinalized, gather path): preserves authored cycle_offset");
        anim::set_layer_weight(da, 1, 0.0f);

        // 6. Valid cycle_offset_param: overrides authored cycle_offset (including 0.0).
        anim::play(da, int32_t(h("CycleValid")), 0, 0.0f, false);
        anim::update_one(da, 0.0f);
        expect(near(btr->local_position.x, 0.6f),
               do_finalize ? "valid cycle_offset_param=0.6 (finalized): overrides authored cycle_offset"
                           : "valid cycle_offset_param=0.6 (unfinalized): overrides authored cycle_offset");
        anim::set_float(da, int32_t(h("CycleOff")), 0.0f);
        anim::update_one(da, 0.1f);
        expect(near(btr->local_position.x, 0.1f),
               do_finalize ? "valid cycle_offset_param=0 (finalized): overrides authored cycle_offset to 0"
                           : "valid cycle_offset_param=0 (unfinalized): overrides authored cycle_offset to 0");

        // 7. Dangling cycle_offset_param on empty-bindings clip: event at 0.3 fires when nt crosses 0.05 (0.25+0.05).
        g_log_target = go;
        g_event_log.clear();
        anim::play(da, int32_t(h("CycleMissingEvOnly")), 0, 0.0f, false);
        anim::update_one(da, 0.0f);  // nt=0, clip_t=0.25
        anim::update_one(da, 0.1f);  // nt=0.1, clip_t=0.35 -> crosses 0.3
        g_log_target = nullptr;
        expect(g_event_log.size() == 1 && g_event_log[0] == "EvHit",
               do_finalize ? "dangling cycle_offset_param (finalized, events-only clip): authored offset applies to events"
                           : "dangling cycle_offset_param (unfinalized, events-only clip): authored offset applies to events");

        player::destroy_immediate(go);
        retire_object(dc);
        retire_object(ev_only);
        retire_object(ramp);
    }

    // 41. Material _<TexName>_ST partial-channel animation + multi-material slot indexing.
    auto pos_binding = [](const char* path) {
        anim::Binding b;
        b.path = path && *path ? h(path) : 0;
        b.type_id = 4;
        b.attribute = anim::kTransformPosition;
        b.curves = 3;
        return b;
    };
    auto prop_binding = [](const char* path, int32_t type_id, const char* attr) {
        anim::Binding b;
        b.path = path && *path ? h(path) : 0;
        b.type_id = type_id;
        b.attribute = h(attr);
        return b;
    };
    auto finalize_ctrl = [](RuntimeAnimatorController* ctrl) {
        if (ctrl && ctrl->data) const_cast<anim::ControllerData*>(ctrl->data.get())->finalize();
    };
    {
        auto* shader0 = new render::Shader();
        shader0->data = std::make_shared<render::ShaderData>();
        {
            render::ShaderProperty tex_p;
            tex_p.name = "_MainTex";
            tex_p.prop = render::property_id("_MainTex");
            tex_p.type = 4;  // Texture
            shader0->data->properties.push_back(tex_p);
        }
        auto* shader1 = new render::Shader();
        shader1->data = std::make_shared<render::ShaderData>();
        {
            render::ShaderProperty tex_p;
            tex_p.name = "_OverlayTex";
            tex_p.prop = render::property_id("_OverlayTex");
            tex_p.type = 4;  // Texture (no entry in m1->props -> must seed default (1,1,0,0))
            shader1->data->properties.push_back(tex_p);
            render::ShaderProperty col_p;
            col_p.name = "_Slot1Color";
            col_p.prop = render::property_id("_Slot1Color");
            col_p.type = 0;  // Color
            shader1->data->properties.push_back(col_p);
        }
        auto* mat0 = new render::Material();
        mat0->shader = shader0;
        const float init_st0[4] = {2.0f, 3.0f, 0.1f, 0.2f};
        mat0->props.set_texture_st(render::property_id("_MainTex"), init_st0);

        auto* mat1 = new render::Material();
        mat1->shader = shader1;
        const float init_col1[4] = {0.25f, 0.4f, 0.6f, 0.9f};
        mat1->props.set_vector(render::property_id("_Slot1Color"), init_col1);

        auto* go_m = make_go("mat-st-root", nullptr);
        auto* mr = new render::MeshRenderer();
        mr->set_shared_materials({mat0, mat1});
        go_m->add_component(mr);

        auto make_mat_attr = [](const char* prop_name, uint32_t top) -> uint32_t {
            return (top << 28) | (h(prop_name) & 0x0fffffffu);
        };
        auto dm = std::make_shared<anim::ClipData>();
        // _MainTex_ST.z (vector component 2 -> top=6), _OverlayTex_ST.w (component 3 -> top=7), _Slot1Color.r (top=0)
        anim::Binding bm0;
        bm0.type_id = int32_t(ClassID::MeshRenderer);
        bm0.custom_type = anim::kCustomRendererMaterial;
        bm0.attribute = make_mat_attr("_MainTex_ST", 6);
        bm0.first_curve = 0;
        anim::Binding bm1;
        bm1.type_id = int32_t(ClassID::MeshRenderer);
        bm1.custom_type = anim::kCustomRendererMaterial;
        bm1.attribute = make_mat_attr("_OverlayTex_ST", 7);
        bm1.first_curve = 1;
        anim::Binding bm2;
        bm2.type_id = int32_t(ClassID::MeshRenderer);
        bm2.custom_type = anim::kCustomRendererMaterial;
        bm2.attribute = make_mat_attr("_Slot1Color", 0);
        bm2.first_curve = 2;
        dm->bindings = {bm0, bm1, bm2};
        dm->constants = {0.75f, 0.5f, 0.8f};
        auto* cm = make_clip("MatST", 1.0f, true, dm);
        auto* cm_empty = make_clip("MatEmpty", 1.0f, true, std::make_shared<anim::ClipData>());
        anim::StateMachine sm_m;
        sm_m.states = {state("Anim", 0), state("Empty", 1)};
        auto* ctrl_m = make_ctrl({cm, cm_empty}, {}, {sm_m}, {anim::Layer{}});
        auto* am = new Animator();
        am->controller = ctrl_m;
        go_m->add_component(am);
        am->ensure_initialized();

        anim::update_one(am, 0.1f);
        const render::PropertySheet* pb = mr->property_block_if_any();
        const render::PropValue* pv_st0 = pb ? pb->find(render::property_id("_MainTex_ST")) : nullptr;
        const render::PropValue* pv_st1 = pb ? pb->find(render::property_id("_OverlayTex_ST")) : nullptr;
        const render::PropValue* pv_col1 = pb ? pb->find(render::property_id("_Slot1Color")) : nullptr;
        float v0[4] = {}, v1[4] = {}, vc[4] = {};
        if (pv_st0) pv_st0->copy_vec4(v0);
        if (pv_st1) pv_st1->copy_vec4(v1);
        if (pv_col1) pv_col1->copy_vec4(vc);
        expect(pv_st0 && near(v0[0], 2.0f) && near(v0[1], 3.0f) && near(v0[2], 0.75f) && near(v0[3], 0.2f),
               "mat-st: _MainTex_ST.z animates while preserving base texture scale (2,3) and offset.y (0.2)");
        expect(pv_st1 && near(v1[0], 1.0f) && near(v1[1], 1.0f) && near(v1[2], 0.0f) && near(v1[3], 0.5f),
               "mat-st: unseeded _OverlayTex_ST.w on material slot 1 seeds default (1,1,0,0) before writing .w");
        expect(pv_col1 && near(vc[0], 0.8f) && near(vc[1], 0.4f) && near(vc[2], 0.6f) && near(vc[3], 0.9f),
               "mat-st: material slot 1 _Slot1Color.r reads/writes slot 1 and preserves g/b/a");

        // WriteDefaults restores original _MainTex_ST.z (0.1), _OverlayTex_ST.w (0.0), _Slot1Color.r (0.25).
        anim::play(am, int32_t(h("Empty")), 0, 0.0f, false);
        anim::update_one(am, 0.1f);
        pb = mr->property_block_if_any();
        pv_st0 = pb ? pb->find(render::property_id("_MainTex_ST")) : nullptr;
        pv_st1 = pb ? pb->find(render::property_id("_OverlayTex_ST")) : nullptr;
        pv_col1 = pb ? pb->find(render::property_id("_Slot1Color")) : nullptr;
        if (pv_st0) pv_st0->copy_vec4(v0);
        if (pv_st1) pv_st1->copy_vec4(v1);
        if (pv_col1) pv_col1->copy_vec4(vc);
        expect(near(v0[2], 0.1f) && near(v0[0], 2.0f) && near(v1[3], 0.0f) && near(v1[0], 1.0f) && near(vc[0], 0.25f),
               "mat-st: WriteDefaults restores original _ST and slot-1 color channels");

        player::destroy_immediate(go_m);
        retire_object(ctrl_m);
        retire_object(cm);
        retire_object(cm_empty);
        retire_object(mat0);
        retire_object(mat1);
        retire_object(shader0);
        retire_object(shader1);
    }

    // 42. RectTransform.m_LocalPosition.{x,y} ignored (Unity parity: only m_AnchoredPosition.{x,y} and
    // m_LocalPosition.z bind on RectTransform) and Tilemap.m_Color.{r,g,b,a}.
    {
        auto* parent_go = new GameObject();
        parent_go->name = "rt-parent";
        auto* parent_rt = new RectTransform();
        parent_rt->size_delta = {200.0f, 100.0f};
        parent_rt->pivot = {0.5f, 0.5f};
        parent_go->add_component(parent_rt);

        auto* child_go = new GameObject();
        child_go->name = "rt-child";
        auto* child_rt = new RectTransform();
        child_rt->anchor_min = {1.0f, 0.5f};
        child_rt->anchor_max = {1.0f, 0.5f};
        child_rt->anchored_position = {10.0f, 20.0f};
        child_rt->local_position = {110.0f, 20.0f, 5.0f};
        child_go->add_component(child_rt);
        child_rt->set_parent(parent_rt, false);

        auto* tm = new render::Tilemap();
        tm->color = {1.0f, 1.0f, 1.0f, 1.0f};
        tm->all_dirty = false;
        const uint64_t tm_ver0 = tm->version;
        child_go->add_component(tm);

        auto drt = std::make_shared<anim::ClipData>();
        auto bapx = prop_binding("rt-child", 224, "m_AnchoredPosition.x");
        bapx.custom_type = anim::kCustomRectTransform;
        bapx.first_curve = 0;
        auto bapy = prop_binding("rt-child", 224, "m_AnchoredPosition.y");
        bapy.custom_type = anim::kCustomRectTransform;
        bapy.first_curve = 1;
        auto bx = prop_binding("rt-child", 224, "m_LocalPosition.x");
        bx.custom_type = anim::kCustomNone;
        bx.first_curve = 2;
        auto by = prop_binding("rt-child", 224, "m_LocalPosition.y");
        by.custom_type = anim::kCustomNone;
        by.first_curve = 3;
        auto bz = prop_binding("rt-child", 224, "m_LocalPosition.z");
        bz.custom_type = anim::kCustomRectTransform;
        bz.first_curve = 4;
        auto br = prop_binding("rt-child", int32_t(ClassID::Tilemap), "m_Color.r");
        br.first_curve = 5;
        auto bg = prop_binding("rt-child", int32_t(ClassID::Tilemap), "m_Color.g");
        bg.first_curve = 6;
        auto bb = prop_binding("rt-child", int32_t(ClassID::Tilemap), "m_Color.b");
        bb.first_curve = 7;
        auto ba = prop_binding("rt-child", int32_t(ClassID::Tilemap), "m_Color.a");
        ba.first_curve = 8;
        drt->bindings = {bapx, bapy, bx, by, bz, br, bg, bb, ba};
        drt->constants = {-16.0f, -7.0f, 1992.5f, -392.2f, -130.0f, 0.25f, 0.5f, 0.75f, 0.4f};
        auto* crt = make_clip("RtTm", 1.0f, true, drt);
        anim::StateMachine sm_rt;
        sm_rt.states = {state("Run", 0)};
        auto* ctrl_rt = make_ctrl({crt}, {}, {sm_rt}, {anim::Layer{}});
        auto* art = new Animator();
        art->controller = ctrl_rt;
        parent_go->add_component(art);
        art->ensure_initialized();

        const uint64_t tver0 = child_rt->transform_version;
        anim::update_one(art, 0.1f);
        const Vector3 eff = child_rt->effective_local_position();
        expect(near(eff.x, 84.0f) && near(eff.y, -7.0f) && near(eff.z, -130.0f) &&
                   near(child_rt->anchored_position.x, -16.0f) && near(child_rt->anchored_position.y, -7.0f) &&
                   child_rt->transform_version > tver0,
               "RectTransform.m_LocalPosition.{x,y} ignored: m_AnchoredPosition.{x,y} and m_LocalPosition.z win");
        expect(near(tm->color.r, 0.25f) && near(tm->color.g, 0.5f) && near(tm->color.b, 0.75f) &&
                   near(tm->color.a, 0.4f) && tm->all_dirty && tm->version > tm_ver0,
               "Tilemap.m_Color.{r,g,b,a}: updates color and marks Tilemap all_dirty");

        anim::write_defaults(art);
        const Vector3 eff_restored = child_rt->effective_local_position();
        expect(near(eff_restored.x, 110.0f) && near(eff_restored.y, 20.0f) && near(eff_restored.z, 5.0f) &&
                   near(tm->color.a, 1.0f),
               "RectTransform & Tilemap.m_Color: write_defaults restores defaults");

        player::destroy_immediate(parent_go);
        retire_object(ctrl_rt);
        retire_object(crt);
    }

    // 43. ParticleSystem module curves (customType=27) with COW config isolation.
    {
        auto shared_cfg = std::make_shared<particles::SystemConfig>();
        shared_cfg->emission.enabled = false;
        shared_cfg->emission.rate_over_time.scalar = 5.0f;
        shared_cfg->shape.radius.value = 1.0f;
        shared_cfg->shape.arc.value = 360.0f;
        shared_cfg->main.start_lifetime.scalar = 2.0f;

        auto* sibling_go = make_go("ps-sibling", nullptr);
        auto* ps_sib = new particles::ParticleSystem();
        ps_sib->config = shared_cfg;
        sibling_go->add_component(ps_sib);

        auto* ps_go = make_go("ps-root", nullptr);
        auto* ps = new particles::ParticleSystem();
        ps->config = shared_cfg;
        ps_go->add_component(ps);
        const uint64_t gver0 = ps->geometry_version;

        auto dps = std::make_shared<anim::ClipData>();
        auto add_ps = [&](const char* attr, float val) {
            anim::Binding b;
            b.type_id = int32_t(ClassID::ParticleSystem);
            b.custom_type = anim::kCustomParticleSystem;
            b.attribute = h(attr);
            b.first_curve = uint32_t(dps->constants.size());
            dps->bindings.push_back(b);
            dps->constants.push_back(val);
        };
        add_ps("EmissionModule.enabled", 1.0f);
        add_ps("EmissionModule.rateOverTime.scalar", 42.0f);
        add_ps("EmissionModule.rateOverDistance.scalar", 3.5f);
        add_ps("ShapeModule.enabled", 0.0f);
        add_ps("ShapeModule.radius.value", 4.25f);
        add_ps("ShapeModule.m_Position.x", 1.0f);
        add_ps("ShapeModule.m_Position.y", 2.0f);
        add_ps("ShapeModule.m_Position.z", 3.0f);
        add_ps("ShapeModule.m_Scale.x", 2.0f);
        add_ps("ShapeModule.m_Scale.y", 3.0f);
        add_ps("ShapeModule.m_Scale.z", 4.0f);
        add_ps("ShapeModule.m_Rotation.x", 10.0f);
        add_ps("ShapeModule.m_Rotation.y", 20.0f);
        add_ps("ShapeModule.m_Rotation.z", 30.0f);
        add_ps("ShapeModule.angle", 45.0f);
        add_ps("ShapeModule.arc.value", 180.0f);
        add_ps("VelocityModule.enabled", 1.0f);
        add_ps("VelocityModule.x.scalar", 5.0f);
        add_ps("VelocityModule.y.scalar", -6.0f);
        add_ps("VelocityModule.z.scalar", 7.0f);
        add_ps("VelocityModule.speedModifier.scalar", 1.5f);
        add_ps("InitialModule.startLifetime.scalar", 3.25f);
        add_ps("InitialModule.startSpeed.scalar", 8.0f);
        add_ps("InitialModule.startSize.scalar", 1.25f);
        add_ps("InitialModule.startSizeY.scalar", 1.5f);
        add_ps("InitialModule.startSizeZ.scalar", 1.75f);
        add_ps("InitialModule.startColor.maxColor.r", 0.2f);
        add_ps("InitialModule.startColor.maxColor.g", 0.4f);
        add_ps("InitialModule.startColor.maxColor.b", 0.6f);
        add_ps("InitialModule.startColor.maxColor.a", 0.8f);
        add_ps("InitialModule.gravityModifier.scalar", -0.5f);
        add_ps("ColorModule.enabled", 1.0f);
        add_ps("NoiseModule.enabled", 1.0f);
        add_ps("NoiseModule.strength.scalar", 2.75f);
        add_ps("NoiseModule.frequency", 1.25f);

        auto* cps = make_clip("PsModules", 1.0f, true, dps);
        anim::StateMachine sm_ps;
        sm_ps.states = {state("Run", 0)};
        auto* ctrl_ps = make_ctrl({cps}, {}, {sm_ps}, {anim::Layer{}});
        auto* aps = new Animator();
        aps->controller = ctrl_ps;
        ps_go->add_component(aps);
        aps->ensure_initialized();

        anim::update_one(aps, 0.1f);
        const auto& c = ps->cfg();
        expect(c.emission.enabled && near(c.emission.rate_over_time.scalar, 42.0f) &&
                   near(c.emission.rate_over_distance.scalar, 3.5f),
               "ParticleSystem: EmissionModule curves animated");
        expect(!c.shape.enabled && near(c.shape.radius.value, 4.25f) && near(c.shape.position.x, 1.0f) &&
                   near(c.shape.position.y, 2.0f) && near(c.shape.position.z, 3.0f) && near(c.shape.scale.x, 2.0f) &&
                   near(c.shape.scale.y, 3.0f) && near(c.shape.scale.z, 4.0f) && near(c.shape.rotation.x, 10.0f) &&
                   near(c.shape.rotation.y, 20.0f) && near(c.shape.rotation.z, 30.0f) && near(c.shape.angle, 45.0f) &&
                   near(c.shape.arc.value, 180.0f),
               "ParticleSystem: ShapeModule curves animated");
        expect(c.velocity.get().enabled && near(c.velocity.get().x.scalar, 5.0f) &&
                   near(c.velocity.get().y.scalar, -6.0f) && near(c.velocity.get().z.scalar, 7.0f) &&
                   near(c.velocity.get().speed_modifier.scalar, 1.5f),
               "ParticleSystem: VelocityModule curves animated");
        expect(near(c.main.start_lifetime.scalar, 3.25f) && near(c.main.start_speed.scalar, 8.0f) &&
                   near(c.main.start_size.scalar, 1.25f) && near(c.main.start_size_y.scalar, 1.5f) &&
                   near(c.main.start_size_z.scalar, 1.75f) && near(c.main.start_color.max_color.r, 0.2f) &&
                   near(c.main.start_color.max_color.g, 0.4f) && near(c.main.start_color.max_color.b, 0.6f) &&
                   near(c.main.start_color.max_color.a, 0.8f) && near(c.main.gravity_modifier.scalar, -0.5f),
               "ParticleSystem: InitialModule curves animated");
        expect(c.color.get().enabled && c.noise.get().enabled && near(c.noise.get().strength.scalar, 2.75f) &&
                   near(c.noise.get().frequency, 1.25f) && ps->geometry_version > gver0,
               "ParticleSystem: ColorModule & NoiseModule curves animated and geometry_version bumped");
        expect(!ps_sib->cfg().emission.enabled && near(ps_sib->cfg().emission.rate_over_time.scalar, 5.0f) &&
                   !ps_sib->cfg().velocity && !ps_sib->cfg().noise,
               "ParticleSystem: COW config clone preserves sibling prefab instance untouched");

        anim::write_defaults(aps);
        expect(!ps->cfg().emission.enabled && near(ps->cfg().emission.rate_over_time.scalar, 5.0f) &&
                   !ps->cfg().velocity.get().enabled && !ps->cfg().noise.get().enabled,
               "ParticleSystem: write_defaults restores pre-bind module values");

        player::destroy_immediate(ps_go);
        player::destroy_immediate(sibling_go);
        retire_object(ctrl_ps);
        retire_object(cps);
    }

    // 44. CanvasGroup clamping + OnCanvasGroupChanged notification.
    {
        static int g_cg_notify_count = 0;
        static int32_t g_cg_notify_target = 0;
        g_cg_notify_count = 0;
        auto* cg_go = make_go("cg-root", nullptr);
        auto* cg = new render::CanvasGroup();
        cg->alpha = 0.5f;
        cg->interactable = true;
        cg->blocks_raycasts = true;
        cg->ignore_parent_groups = false;
        cg_go->add_component(cg);
        auto* cg_child = make_go("cg-child", cg_go->transform());
        auto* mb = new MonoBehaviour();
        mb->did_awake = true;
        cg_child->add_component(mb);
        g_cg_notify_target = mb->instance_id;

        auto dcg = std::make_shared<anim::ClipData>();
        add_streamed_curve(*dcg, {{0.0f, 1.5f}, {0.5f, 1.5f}, {1.0f, -0.25f}}, false);
        add_streamed_curve(*dcg, {{0.0f, 0.0f}, {0.5f, 0.0f}, {1.0f, 1.0f}}, false);
        add_streamed_curve(*dcg, {{0.0f, 0.0f}}, false);
        add_streamed_curve(*dcg, {{0.0f, 1.0f}}, false);
        auto ba = prop_binding("", int32_t(ClassID::CanvasGroup), "m_Alpha");
        ba.first_curve = 0;
        auto bi = prop_binding("", int32_t(ClassID::CanvasGroup), "m_Interactable");
        bi.first_curve = 1;
        auto bb = prop_binding("", int32_t(ClassID::CanvasGroup), "m_BlocksRaycasts");
        bb.first_curve = 2;
        auto bg = prop_binding("", int32_t(ClassID::CanvasGroup), "m_IgnoreParentGroups");
        bg.first_curve = 3;
        dcg->bindings = {ba, bi, bb, bg};
        auto* ccg = make_clip("CgAnim", 1.0f, false, dcg);
        anim::StateMachine sm_cg;
        sm_cg.states = {state("Run", 0)};
        auto* ctrl_cg = make_ctrl({ccg}, {}, {sm_cg}, {anim::Layer{}});
        auto* acg = new Animator();
        acg->controller = ctrl_cg;
        cg_go->add_component(acg);
        acg->ensure_initialized();

        auto prev_obs = player::detail::g_hierarchy_observer;
        player::detail::g_hierarchy_observer = [](int32_t bid, const char* msg) {
            if (bid == g_cg_notify_target && std::strcmp(msg, "OnCanvasGroupChanged") == 0) g_cg_notify_count++;
        };
        anim::play(acg, int32_t(h("Run")), 0, 0.0f, false);
        anim::update_one(acg, 0.0f);  // t=0: alpha 0.5->1.0 (clamped from 1.5), interactable->0, blocks->0, ignore->1
        const int count_after_t0 = g_cg_notify_count;
        expect(near(cg->alpha, 1.0f) && !cg->interactable && !cg->blocks_raycasts && cg->ignore_parent_groups &&
                   count_after_t0 == 4,
               "CanvasGroup: clamps alpha>1 to 1.0, sets flags, and notifies OnCanvasGroupChanged on each change");

        anim::update_one(acg, 0.25f);  // t=0.25: alpha still 1.5 (clamped 1.0), flags unchanged -> no spurious notify
        expect(near(cg->alpha, 1.0f) && g_cg_notify_count == count_after_t0,
               "CanvasGroup: overshooting alpha at already-clamped 1.0 does not spam OnCanvasGroupChanged");

        anim::update_one(acg, 0.75f);  // t=1.0: alpha 1.0->0.0 (clamped from -0.25), interactable 0->1
        expect(near(cg->alpha, 0.0f) && cg->interactable && g_cg_notify_count == count_after_t0 + 2,
               "CanvasGroup: clamps alpha<0 to 0.0 and notifies OnCanvasGroupChanged on subsequent changes");
        player::detail::g_hierarchy_observer = prev_obs;

        player::destroy_immediate(cg_go);
        retire_object(ctrl_cg);
        retire_object(ccg);
    }

    // 45. CullUpdateTransforms: self-enabling renderer, AnimatorFloat/Collider2D, ParticleSystemRenderer, CanvasRenderer.
    {
        auto* cam_go = make_go("cull45-cam", nullptr);
        auto* cam = new Camera();
        cam->orthographic = true;
        cam->orthographic_size = 5.0f;
        cam->culling_mask = 0xffffffffu;
        cam_go->add_component(cam);

        // 45a. Self-enabling SpriteRenderer + AnimatorFloat + Collider2D while Transform/color stay culled off-screen.
        auto d45 = std::make_shared<anim::ClipData>();
        anim::Binding b_pos = pos_binding("");
        b_pos.first_curve = 0;
        anim::Binding b_col = prop_binding("", int32_t(ClassID::SpriteRenderer), "m_Color.a");
        b_col.first_curve = 3;
        anim::Binding b_ren = prop_binding("", int32_t(ClassID::SpriteRenderer), "m_Enabled");
        b_ren.first_curve = 4;
        anim::Binding b_flt;
        b_flt.type_id = int32_t(ClassID::Animator);
        b_flt.attribute = h("Charge");
        b_flt.first_curve = 5;
        anim::Binding b_c2d = prop_binding("", int32_t(ClassID::BoxCollider2D), "m_Size.x");
        b_c2d.first_curve = 6;
        d45->bindings = {b_pos, b_col, b_ren, b_flt, b_c2d};
        d45->constants = {2.0f, 0.0f, 0.0f, 0.2f, 1.0f, 42.0f, 5.0f};
        auto* c45 = make_clip("SelfEnable", 1.0f, true, d45);
        anim::StateMachine sm45;
        sm45.states = {state("Run", 0)};
        auto* ctrl45 = make_ctrl({c45}, {{h("Charge"), anim::kParamFloat, 0.0f}}, {sm45}, {anim::Layer{}});
        auto* go45 = make_go("cull45-go", nullptr);
        auto* sr45 = new render::SpriteRenderer();
        sr45->enabled = false;  // starts disabled -> animator_visible() is false!
        sr45->color = {1.0f, 1.0f, 1.0f, 1.0f};
        go45->add_component(sr45);
        auto* box45 = new physics2d::Collider2D(ClassID::BoxCollider2D);
        box45->size = {1.0f, 1.0f};
        go45->add_component(box45);
        auto* a45 = new Animator();
        a45->culling_mode = 1;  // CullUpdateTransforms
        a45->controller = ctrl45;
        go45->add_component(a45);
        a45->ensure_initialized();

        // Step 1: starts invisible (sr45->enabled == false). Non-culled slots still execute, Transform/color culled.
        anim::update_one(a45, 0.1f);
        expect(sr45->enabled == true && near(anim::get_float(a45, int32_t(h("Charge"))), 42.0f) &&
                   near(box45->size.x, 5.0f) && near(go45->transform()->local_position.x, 0.0f) &&
                   near(sr45->color.a, 1.0f),
               "CullUpdateTransforms: self-enables renderer and updates AnimatorFloat/Collider2D while culling Transform/color");

        // Step 2: sr45 is now enabled & on-screen -> Transform and color write immediately!
        anim::update_one(a45, 0.1f);
        expect(near(go45->transform()->local_position.x, 2.0f) && near(sr45->color.a, 0.2f),
               "CullUpdateTransforms: once self-enabled renderer is visible, Transform and color update");

        // 45b. ParticleSystemRenderer visibility tracking in rt.renderers.
        auto dps_cull = std::make_shared<anim::ClipData>();
        dps_cull->bindings = {pos_binding("child")};
        dps_cull->constants = {7.0f, 0.0f, 0.0f};
        auto* cps_cull = make_clip("PsCull", 1.0f, true, dps_cull);
        anim::StateMachine sm_psc;
        sm_psc.states = {state("Run", 0)};
        auto* ctrl_psc = make_ctrl({cps_cull}, {}, {sm_psc}, {anim::Layer{}});
        auto* go_psc = make_go("cull45-psr", nullptr);
        auto* ch_psc = make_go("child", go_psc->transform());
        auto* ps_comp = new particles::ParticleSystem();
        auto* psr = new particles::ParticleSystemRenderer();
        go_psc->add_component(ps_comp);
        go_psc->add_component(psr);
        auto* a_psc = new Animator();
        a_psc->culling_mode = 1;
        a_psc->controller = ctrl_psc;
        go_psc->add_component(a_psc);
        a_psc->ensure_initialized();

        // Off-screen emitter -> culled.
        go_psc->transform()->set_local_position({200.0f, 0.0f, 0.0f});
        anim::update_one(a_psc, 0.1f);
        expect(near(ch_psc->transform()->local_position.x, 0.0f),
               "CullUpdateTransforms: off-screen ParticleSystemRenderer culls Transform writes");
        // On-screen emitter -> visible, writes Transform.
        go_psc->transform()->set_local_position({0.0f, 0.0f, 0.0f});
        anim::update_one(a_psc, 0.1f);
        expect(near(ch_psc->transform()->local_position.x, 7.0f),
               "CullUpdateTransforms: on-screen ParticleSystemRenderer marks Animator visible");

        // 45c. CanvasRenderer visibility tracking (even under ScreenSpaceOverlay with no cameras).
        auto* canvas_go = make_go("cull45-canvas", nullptr);
        auto* canvas = new render::Canvas();
        canvas->render_mode = 0;  // ScreenSpaceOverlay
        canvas_go->add_component(canvas);
        auto* ui_go = make_go("cull45-ui", canvas_go->transform());
        auto* ui_ch = make_go("child", ui_go->transform());
        auto* cr = new render::CanvasRenderer();
        ui_go->add_component(cr);
        auto* a_ui = new Animator();
        a_ui->culling_mode = 1;
        a_ui->controller = ctrl_psc;
        ui_go->add_component(a_ui);
        a_ui->ensure_initialized();

        cr->set_cull(true);
        anim::update_one(a_ui, 0.1f);
        expect(near(ui_ch->transform()->local_position.x, 0.0f),
               "CullUpdateTransforms: culled CanvasRenderer skips Transform writes");
        cr->set_cull(false);
        anim::update_one(a_ui, 0.1f);
        expect(near(ui_ch->transform()->local_position.x, 7.0f),
               "CullUpdateTransforms: active ScreenSpaceOverlay CanvasRenderer marks Animator visible");

        player::destroy_immediate(canvas_go);
        player::destroy_immediate(go_psc);
        player::destroy_immediate(go45);
        player::destroy_immediate(cam_go);
        retire_object(ctrl_psc);
        retire_object(cps_cull);
        retire_object(ctrl45);
        retire_object(c45);
    }

    // 46. PlayInFixedTime & CrossFadeInFixedTime respect State::speed and speedMultiplier.
    {
        auto d46 = std::make_shared<anim::ClipData>();
        anim::Binding bp = pos_binding("");
        bp.first_curve = 0;
        d46->bindings = {bp};
        add_streamed_curve(*d46, {{0.0f, 0.0f}, {2.0f, 10.0f}}, true);
        add_streamed_curve(*d46, {{0.0f, 0.0f}}, false);
        add_streamed_curve(*d46, {{0.0f, 0.0f}}, false);
        auto* c46 = make_clip("Ramp2s", 2.0f, false, d46);

        anim::State st_idle = state("Idle", 0);
        anim::State st_fast = state("Fast", 0);
        st_fast.speed = 2.0f;
        st_fast.speed_param = h("SpeedMult");
        anim::StateMachine sm46;
        sm46.states = {st_idle, st_fast};
        auto* ctrl46 = make_ctrl({c46}, {{h("SpeedMult"), anim::kParamFloat, 1.0f}}, {sm46}, {anim::Layer{}});
        finalize_ctrl(ctrl46);

        auto* a46 = make_animator("fixed-time-speed", ctrl46);
        anim::StateInfo si;

        // speed = 2.0, SpeedMult = 1.0 -> rate = 2.0, len = 2.0 -> 0.5s fixed = nt 0.5 -> x = 5.0.
        anim::play(a46, int32_t(h("Fast")), 0, 0.5f, true);
        anim::update_one(a46, 0.0f);
        expect(anim::state_info(a46, 0, false, &si) && near(si.normalized_time, 0.5f) &&
                   near(a46->game_object->transform()->local_position.x, 5.0f),
               "PlayInFixedTime: scales offset by State::speed (2.0)");

        // speed = 2.0, SpeedMult = 0.5 -> rate = 1.0, len = 2.0 -> 0.5s fixed = nt 0.25 -> x = 2.5.
        anim::set_float(a46, int32_t(h("SpeedMult")), 0.5f);
        anim::play(a46, int32_t(h("Fast")), 0, 0.5f, true);
        anim::update_one(a46, 0.0f);
        expect(anim::state_info(a46, 0, false, &si) && near(si.normalized_time, 0.25f) &&
                   near(a46->game_object->transform()->local_position.x, 2.5f),
               "PlayInFixedTime: scales offset by State::speed * speedMultiplier (2.0 * 0.5)");

        // CrossFadeInFixedTime: destination offset scaled by effective rate (2.0 * 0.5 = 1.0 -> nt = 0.25).
        anim::play(a46, int32_t(h("Idle")), 0, 0.0f, false);
        anim::update_one(a46, 0.0f);
        anim::cross_fade(a46, int32_t(h("Fast")), 0.5f, 0, 0.5f, 0.0f, true);
        expect(anim::state_info(a46, 0, true, &si) && near(si.normalized_time, 0.25f),
               "CrossFadeInFixedTime: scales destination offset by State::speed * speedMultiplier");

        // Zero effective rate: nt clamps to 0.0 (no NaN/Inf).
        anim::set_float(a46, int32_t(h("SpeedMult")), 0.0f);
        anim::play(a46, int32_t(h("Fast")), 0, 0.5f, true);
        expect(anim::state_info(a46, 0, false, &si) && std::isfinite(si.normalized_time) &&
                   near(si.normalized_time, 0.0f),
               "PlayInFixedTime: zero speedMultiplier produces finite nt=0");

        player::destroy_immediate(a46->game_object);
        retire_object(ctrl46);
        retire_object(c46);
    }

    // 47. MultiPoseSnap must not hit/store when track_hold && has_active_upper_layer && base_wd < 1.0f.
    {
        auto* c_empty = make_clip("EmptyHold", 1.0f, true, std::make_shared<anim::ClipData>());
        auto d_up = std::make_shared<anim::ClipData>();
        d_up->bindings = {pos_binding("")};
        d_up->constants = {10.0f, 0.0f, 0.0f};
        auto* c_up = make_clip("UpperPose", 1.0f, true, d_up);

        anim::State st_hold = state("Hold", 0);
        st_hold.write_defaults = false;
        anim::StateMachine sm_base;
        sm_base.states = {st_hold};
        anim::StateMachine sm_up;
        sm_up.states = {state("Upper", 1)};
        anim::Layer l0, l1;
        l0.state_machine = 0;
        l1.state_machine = 1;
        l1.default_weight = 0.5f;
        auto* ctrl47 = make_ctrl({c_empty, c_up}, {}, {sm_base, sm_up}, {l0, l1});
        finalize_ctrl(ctrl47);

        auto* a47 = make_animator("multipose-wd-false", ctrl47);
        Transform* t47 = a47->game_object->transform();
        t47->set_local_position({2.0f, 0.0f, 0.0f});

        // Frame 1 (stationary dt=0): upper layer blends scene (2.0) with Upper (10.0) at 0.5 -> 6.0.
        anim::update_one(a47, 0.0f);
        expect(near(t47->local_position.x, 6.0f),
               "MultiPoseSnap WD=false: frame 1 blends scene 2.0 with upper 10.0 -> 6.0");

        // Between stationary frames, script writes 4.0 to the Transform.
        t47->set_local_position({4.0f, 0.0f, 0.0f});
        // Frame 2 (stationary dt=0): must NOT reuse stale MultiPoseSnap (6.0); must blend 4.0 with 10.0 -> 7.0!
        anim::update_one(a47, 0.0f);
        expect(near(t47->local_position.x, 7.0f),
               "MultiPoseSnap WD=false: script write 4.0 between stationary frames blends to 7.0 (not clobbered)");

        player::destroy_immediate(a47->game_object);
        retire_object(ctrl47);
        retire_object(c_empty);
        retire_object(c_up);
    }

    // 52. Legacy Animation & runtime AnimationClip API (SetCurve, ClearCurves, EnsureQuaternionContinuity,
    //     AddEvent/set_events, SampleAnimation, AddClip/sub-clip/RemoveClip, Blend/CrossFade/Queued/SyncLayer,
    //     MixingTransform, layer normalization, reverse loop events, animatePhysics, disable vs deactivate).
    {
        auto make_linear_curve = [](float t0, float v0, float t1, float v1) {
            auto c = std::make_unique<NativeAnimationCurve>();
            const float slope = (t1 > t0) ? (v1 - v0) / (t1 - t0) : 0.0f;
            c->keys.push_back({t0, v0, slope, slope, 0, 0.0f, 0.0f});
            c->keys.push_back({t1, v1, slope, slope, 0, 0.0f, 0.0f});
            return c;
        };

        // Runtime AnimationClip SetCurve, partial Transform channels, ClearCurves, SampleAnimation.
        auto* rc = new AnimationClip();
        rc->legacy = true;
        rc->length = 1.0f;
        rc->runtime_created = true;
        rc->sample_rate = 8.0f;
        rc->wrap_mode = 2;  // Loop

        {
            auto* go = make_go("LegacyEuler", nullptr);
            auto* legacy = new Animation();
            legacy->play_automatically = false;
            go->add_component(legacy);
            auto* turn = new AnimationClip();
            turn->legacy = turn->runtime_created = true;
            auto angle = make_linear_curve(0, 0, 1, 90);
            for (const char* prop : {"localEulerAnglesRaw.x", "localEulerAnglesRaw.z"})
                expect(turn->set_curve("", int32_t(ClassID::Transform), nullptr, prop, angle.get()),
                       "legacy SetCurve accepts raw Euler components");
            legacy->add_clip(turn, "Turn");
            auto* st = legacy->state("Turn");
            st->enabled = true;
            st->weight = 1;
            st->time = .5f;
            legacy->evaluate(0, true);
            expect(same_rotation(go->transform()->local_rotation, anim::euler_degrees({45, 0, 45})),
                   "legacy raw Euler curves default to ZXY");
            player::destroy_immediate(go);
            retire_object(turn);
            flush_graveyard();
        }

        auto px = make_linear_curve(0.0f, 0.0f, 1.0f, 8.0f);
        rc->set_curve("", int32_t(ClassID::Transform), nullptr, "localPosition.x", px.get());
        expect(near(rc->length, 1.0f), "runtime AnimationClip: SetCurve sets length");

        GameObject* go48 = make_go("legacy-rt", nullptr);
        go48->transform()->set_local_position({0.0f, 7.0f, 9.0f});
        rc->sample_animation(go48, 0.25f, 1);
        expect(near(go48->transform()->local_position.x, 2.0f) &&
                   near(go48->transform()->local_position.y, 0.0f) &&
                   near(go48->transform()->local_position.z, 0.0f),
               "runtime AnimationClip: SampleAnimation evaluates partial localPosition.x with zeroed y/z");
        rc->sample_animation(go48, 1.25f, 2);  // Loop wraps 1.25 -> 0.25
        expect(near(go48->transform()->local_position.x, 2.0f),
               "runtime AnimationClip: SampleAnimation Loop wraps time");
        rc->sample_animation(go48, 1.25f, 4);  // PingPong wraps 1.25 -> 0.75 -> 6.0
        expect(near(go48->transform()->local_position.x, 6.0f),
               "runtime AnimationClip: SampleAnimation PingPong wraps time");

        // EnsureQuaternionContinuity flips negated hemisphere and interpolates shortest arc.
        auto* qclip = new AnimationClip();
        qclip->legacy = true;
        qclip->length = 1.0f;
        qclip->runtime_created = true;
        const float s45 = std::sin(3.14159265f * 0.25f);
        const float c45 = std::cos(3.14159265f * 0.25f);
        auto qx = make_linear_curve(0.0f, 0.0f, 1.0f, 0.0f);
        auto qy = make_linear_curve(0.0f, 0.0f, 1.0f, 0.0f);
        auto qz = make_linear_curve(0.0f, 0.0f, 1.0f, -s45);
        auto qw = make_linear_curve(0.0f, 1.0f, 1.0f, -c45);
        qclip->set_curve("", int32_t(ClassID::Transform), nullptr, "localRotation.x", qx.get());
        qclip->set_curve("", int32_t(ClassID::Transform), nullptr, "localRotation.y", qy.get());
        qclip->set_curve("", int32_t(ClassID::Transform), nullptr, "localRotation.z", qz.get());
        qclip->set_curve("", int32_t(ClassID::Transform), nullptr, "localRotation.w", qw.get());
        qclip->ensure_quaternion_continuity();
        qclip->sample_animation(go48, 0.5f, 1);
        const float expected_sin225 = std::sin(3.14159265f * 0.125f);
        expect(near(std::fabs(go48->transform()->local_rotation.z), expected_sin225, 1e-2f),
               "runtime AnimationClip: EnsureQuaternionContinuity takes shortest arc");

        // Events sorting & ClearCurves preserving events.
        anim::Event e1;
        e1.time = 0.5f;
        e1.function = "EvB";
        anim::Event e2;
        e2.time = 0.1f;
        e2.function = "EvA";
        rc->add_event(e1);
        rc->add_event(e2);
        expect(rc->data && rc->data->events.size() == 2 && rc->data->events[0].function == "EvA" &&
                   rc->data->events[1].function == "EvB",
               "runtime AnimationClip: AddEvent sorts events by time");
        rc->clear_curves();
        expect(rc->data && rc->data->bindings.empty() && rc->data->events.size() == 2 && near(rc->length, 0.5f),
               "runtime AnimationClip: ClearCurves clears curves and preserves events");
        rc->set_events({});
        expect(rc->data && rc->data->events.empty() && near(rc->length, 1.0f),
               "runtime AnimationClip: empty clip has length 1.0");

        // Legacy Animation: AddClip sub-range + addLoopFrame, RemoveClip, layer normalization, CrossFade, Blend,
        // MixingTransform, SyncLayer, PlayQueued, animatePhysics.
        auto* clipA = new AnimationClip();
        clipA->name = "ClipA";
        clipA->legacy = true;
        clipA->sample_rate = 8.0f;
        clipA->wrap_mode = 2;  // Loop
        clipA->set_curve("", int32_t(ClassID::Transform), nullptr, "localPosition.x", px.get());

        auto* clipB = new AnimationClip();
        clipB->name = "ClipB";
        clipB->legacy = true;
        clipB->sample_rate = 8.0f;
        clipB->wrap_mode = 2;  // Loop
        auto px20 = make_linear_curve(0.0f, 20.0f, 1.0f, 20.0f);
        clipB->set_curve("", int32_t(ClassID::Transform), nullptr, "localPosition.x", px20.get());

        GameObject* child48 = make_go("Child", go48->transform());
        auto* mixClip = new AnimationClip();
        mixClip->name = "Mix";
        mixClip->legacy = true;
        mixClip->wrap_mode = 2;
        auto c50 = make_linear_curve(0.0f, 50.0f, 1.0f, 50.0f);
        auto c60 = make_linear_curve(0.0f, 60.0f, 1.0f, 60.0f);
        mixClip->set_curve("", int32_t(ClassID::Transform), nullptr, "localPosition.x", c50.get());
        mixClip->set_curve("Child", int32_t(ClassID::Transform), nullptr, "localPosition.x", c60.get());

        auto* anim48 = new Animation();
        anim48->play_automatically = false;
        go48->add_component(anim48);
        anim48->add_clip(clipA, "ClipA");
        anim48->add_clip(clipA, "sub", 2, 6, true);
        anim48->add_clip(clipB, "ClipB");
        anim48->add_clip(mixClip, "Mix");

        AnimationState* st_sub = anim48->state("sub");
        expect(st_sub && near(st_sub->length(), 0.625f),
               "legacy Animation: AddClip sub-range with addLoopFrame sets length = (last-first+1)/fps");
        st_sub->enabled = true;
        st_sub->weight = 1.0f;
        st_sub->time = 0.0f;
        anim48->evaluate(0.0f, true);
        const float sub0 = go48->transform()->local_position.x;
        st_sub->time = 0.625f;
        anim48->evaluate(0.0f, true);
        const float sub_loop = go48->transform()->local_position.x;
        expect(near(sub0, 2.0f) && near(sub_loop, 2.0f),
               "legacy Animation: AddClip sub-range loop frame returns to start frame value");
        anim48->stop_all();

        // Single Blend state with weight 0.5 normalizes to 1.0.
        go48->transform()->set_local_position({2.0f, 0.0f, 0.0f});
        AnimationState* stB = anim48->state("ClipB");
        stB->enabled = true;
        stB->weight = 0.5f;
        anim48->evaluate(0.0f, true);
        expect(near(go48->transform()->local_position.x, 20.0f),
               "legacy Animation: single Blend state normalizes weight < 1 to 1.0");
        anim48->stop_all();

        // MixingTransform restricts state to Child.
        go48->transform()->set_local_position({2.0f, 0.0f, 0.0f});
        child48->transform()->set_local_position({2.0f, 0.0f, 0.0f});
        AnimationState* stMix = anim48->state("Mix");
        stMix->add_mixing_transform(child48->transform(), true);
        stMix->enabled = true;
        stMix->weight = 1.0f;
        anim48->evaluate(0.0f, true);
        expect(near(go48->transform()->local_position.x, 2.0f) &&
                   near(child48->transform()->local_position.x, 60.0f),
               "legacy Animation: AddMixingTransform restricts animation to child subtree");
        anim48->stop_all();

        // CrossFade fades out ClipA and fades in ClipB.
        auto c10 = make_linear_curve(0.0f, 10.0f, 1.0f, 10.0f);
        auto* clip10 = new AnimationClip();
        clip10->name = "C10";
        clip10->legacy = true;
        clip10->wrap_mode = 2;
        clip10->set_curve("", int32_t(ClassID::Transform), nullptr, "localPosition.x", c10.get());
        anim48->add_clip(clip10, "C10");
        anim48->play(anim48->state("C10"), 0);
        anim48->cross_fade(anim48->state("ClipB"), 0.25f, 0);
        anim48->evaluate(0.125f);  // entry frame (t=0)
        anim48->evaluate(0.125f);  // half fade (w=0.5 / 0.5 -> x=15)
        expect(near(anim48->state("C10")->weight, 0.5f) && near(anim48->state("ClipB")->weight, 0.5f) &&
                   near(go48->transform()->local_position.x, 15.0f),
               "legacy Animation: CrossFade interpolates weights and pose cleanly");
        anim48->evaluate(0.125f);  // fade reaches 0/1
        anim48->evaluate(0.125f);  // C10 stops on frame after reaching 0
        expect(!anim48->state("C10")->enabled && anim48->state("ClipB")->enabled &&
                   near(anim48->state("ClipB")->weight, 1.0f),
               "legacy Animation: CrossFade disables faded-out state on frame after reaching 0");

        // RemoveClip by name and clip.
        const int32_t count_before = anim48->clip_count();
        anim48->remove_clip("C10");
        expect(anim48->clip_count() == count_before - 1 && anim48->state("C10") == nullptr,
               "legacy Animation: RemoveClip(name) removes state");
        anim48->remove_clip(clipB);
        expect(anim48->state("ClipB") == nullptr, "legacy Animation: RemoveClip(clip) removes matching state");

        // B1: Legacy Animation uses dedicated kObserverLegacyAnimation without setting kObserverUi
        //     or bumping ui_structure_generation() on SetActive / reparent / destroy.
        {
            GameObject* parent3d = make_go("legacy-3d-parent", nullptr);
            GameObject* actor3d = make_go("legacy-3d-actor", nullptr);
            auto* a3d = new Animation();
            a3d->play_automatically = true;
            actor3d->add_component(a3d);
            a3d->add_clip(clipA, "ClipA");
            a3d->default_clip_id = clipA->instance_id;

            expect(actor3d->has_activity_observer(GameObject::kObserverLegacyAnimation) &&
                       !actor3d->has_activity_observer(GameObject::kObserverUi),
                   "legacy Animation: sets kObserverLegacyAnimation without kObserverUi");

            const uint64_t ui_gen_before = ui_structure_generation();
            a3d->play(a3d->state("ClipA"), 0);
            expect(a3d->state("ClipA")->enabled, "legacy Animation: 3D actor plays before deactivation");
            actor3d->set_active_self(false);
            expect(!a3d->state("ClipA")->enabled,
                   "legacy Animation: SetActive(false) stops states immediately via kObserverLegacyAnimation");
            actor3d->set_active_self(true);
            expect(a3d->state("ClipA")->enabled,
                   "legacy Animation: SetActive(true) triggers playAutomatically via kObserverLegacyAnimation");
            actor3d->transform()->set_parent(parent3d->transform(), false);
            player::destroy_immediate(actor3d);
            player::destroy_immediate(parent3d);
            expect(ui_structure_generation() == ui_gen_before,
                   "legacy Animation: SetActive / reparent / destroy of 3D legacy actor does not bump ui_structure_generation");
        }

        // B2: Repeated SetCurve mutations bump data_version and rebind cleanly (immune to ClipData* ABA reuse),
        //     and non-legacy clips reject SetCurve / ClearCurves / EnsureQuaternionContinuity without mutating ClipData.
        {
            auto* mut_clip = new AnimationClip();
            mut_clip->name = "Mut";
            mut_clip->legacy = true;
            mut_clip->wrap_mode = 2;
            auto cx = make_linear_curve(0.0f, 3.0f, 1.0f, 3.0f);
            auto cy = make_linear_curve(0.0f, 7.0f, 1.0f, 7.0f);
            auto csx = make_linear_curve(0.0f, 4.0f, 1.0f, 4.0f);
            mut_clip->set_curve("", int32_t(ClassID::Transform), nullptr, "localPosition.x", cx.get());
            const uint64_t v1 = mut_clip->data_version;

            GameObject* mut_go = make_go("legacy-mut", nullptr);
            auto* mut_anim = new Animation();
            mut_anim->play_automatically = false;
            mut_go->add_component(mut_anim);
            mut_anim->add_clip(mut_clip, "Mut");
            mut_anim->play(mut_anim->state("Mut"), 0);
            mut_anim->evaluate(0.0f);
            expect(near(mut_go->transform()->local_position.x, 3.0f),
                   "legacy Animation: initial runtime SetCurve binds and writes localPosition.x");

            // Replace curves repeatedly so freed ClipData memory may be recycled at the same address.
            mut_clip->clear_curves();
            mut_clip->set_curve("", int32_t(ClassID::Transform), nullptr, "localScale.x", csx.get());
            const uint64_t v2 = mut_clip->data_version;
            mut_anim->evaluate(0.1f);
            expect(v2 > v1 && near(mut_go->transform()->local_scale.x, 4.0f),
                   "legacy Animation: SetCurve after ClearCurves bumps data_version and rebinds localScale.x");

            mut_clip->clear_curves();
            mut_clip->set_curve("", int32_t(ClassID::Transform), nullptr, "localPosition.y", cy.get());
            const uint64_t v3 = mut_clip->data_version;
            mut_anim->evaluate(0.1f);
            expect(v3 > v2 && near(mut_go->transform()->local_position.y, 7.0f),
                   "legacy Animation: repeated SetCurve rebinds cleanly without ClipData* ABA hazard");

            // Non-legacy clip immutability guard.
            auto* nonleg = new AnimationClip();
            nonleg->legacy = false;
            auto orig_data = std::make_shared<anim::ClipData>();
            orig_data->start = 0.0f;
            orig_data->stop = 1.0f;
            orig_data->ensure_meta();
            nonleg->data = orig_data;
            const uint64_t nl_ver = nonleg->data_version;
            expect(!nonleg->set_curve("", int32_t(ClassID::Transform), nullptr, "localPosition.x", cx.get()),
                   "AnimationClip: SetCurve rejects non-legacy clip");
            nonleg->clear_curves();
            nonleg->ensure_quaternion_continuity();
            expect(nonleg->data == orig_data && nonleg->data_version == nl_ver,
                   "AnimationClip: non-legacy clip ClipData remains immutable across SetCurve/ClearCurves/EnsureQuaternionContinuity");

            player::destroy_immediate(mut_go);
            retire_object(nonleg);
            retire_object(mut_clip);
        }

        // Non-blocking #2: clone_clip fallback on loaded/dense clip clamps extreme frame ranges safely.
        {
            auto d_loaded = std::make_shared<anim::ClipData>();
            anim::Binding b{};
            b.path = 0;
            b.type_id = 4;
            b.custom_type = anim::kCustomTransform;
            b.attribute = anim::kTransformPosition;
            b.curves = 3;
            b.first_curve = 0;
            d_loaded->bindings.push_back(b);
            d_loaded->binding_scripts.push_back(nullptr);
            d_loaded->binding_script_resolved.push_back(0);
            d_loaded->constants = {5.0f, 6.0f, 7.0f};
            d_loaded->start = 0.0f;
            d_loaded->stop = 0.5f;
            d_loaded->ensure_meta();
            auto* loaded_clip = new AnimationClip();
            loaded_clip->legacy = true;
            loaded_clip->sample_rate = 10.0f;
            loaded_clip->length = 0.5f;
            loaded_clip->data = d_loaded;

            AnimationClip* clamped = loaded_clip->clone_clip("Clamped", INT32_MIN, 1000000, false);
            expect(clamped && clamped->data && clamped->data->dense_frames == 6 && near(clamped->length, 0.5f),
                   "AnimationClip::clone_clip: clamps extreme [INT32_MIN, 1000000] range safely without overflow/OOM");
            retire_object(clamped);
            retire_object(loaded_clip);
        }

        // Non-blocking #4: PlayQueued triggers independently per layer on the same tick.
        {
            GameObject* ql_go = make_go("legacy-ql", nullptr);
            auto* ql_anim = new Animation();
            ql_anim->play_automatically = false;
            ql_go->add_component(ql_anim);

            auto make_const_clip = [&](const char* nm, const char* prop, float val, float len) {
                auto* cl = new AnimationClip();
                cl->name = nm;
                cl->legacy = true;
                cl->wrap_mode = 1;  // Once
                auto cv = make_linear_curve(0.0f, val, len, val);
                cl->set_curve("", int32_t(ClassID::Transform), nullptr, prop, cv.get());
                return cl;
            };
            AnimationClip* l0a = make_const_clip("L0A", "localPosition.x", 1.0f, 0.25f);
            AnimationClip* l0b = make_const_clip("L0B", "localPosition.x", 2.0f, 0.25f);
            AnimationClip* l1a = make_const_clip("L1A", "localScale.x", 3.0f, 0.25f);
            AnimationClip* l1b = make_const_clip("L1B", "localScale.x", 4.0f, 0.25f);
            ql_anim->add_clip(l0a, "L0A");
            ql_anim->add_clip(l0b, "L0B");
            ql_anim->add_clip(l1a, "L1A");
            ql_anim->add_clip(l1b, "L1B");
            ql_anim->state("L0A")->layer = 0;
            ql_anim->state("L0B")->layer = 0;
            ql_anim->state("L1A")->layer = 1;
            ql_anim->state("L1B")->layer = 1;

            ql_anim->play(ql_anim->state("L0A"), 0);
            ql_anim->play(ql_anim->state("L1A"), 0);
            AnimationState* q0 = ql_anim->play_queued("L0B", 0, 0);
            AnimationState* q1 = ql_anim->play_queued("L1B", 0, 0);
            ql_anim->evaluate(0.125f);  // entry (t=0)
            ql_anim->evaluate(0.125f);  // t=0.125
            ql_anim->evaluate(0.125f);  // t=0.25 (at end)
            ql_anim->evaluate(0.125f);  // t=0.375 -> both L0A and L1A finish, BOTH q0 and q1 start!
            expect(q0 && q0->enabled && q1 && q1->enabled &&
                       near(ql_go->transform()->local_position.x, 2.0f) &&
                       near(ql_go->transform()->local_scale.x, 4.0f),
                   "legacy Animation: PlayQueued triggers independently on both layer 0 and layer 1 in the same tick");

            player::destroy_immediate(ql_go);
            retire_object(l1b);
            retire_object(l1a);
            retire_object(l0b);
            retire_object(l0a);
        }

        player::destroy_immediate(go48);
        retire_object(clip10);
        retire_object(mixClip);
        retire_object(clipB);
        retire_object(clipA);
        retire_object(qclip);
        retire_object(rc);
    }

    {
        Transform target;
        anim::TransformWriteBatch batch(0);
        batch.mark(&target);
        const auto first = target.transform_version;
        batch.mark(&target);
        expect(target.transform_version == first + 1 && target.transform_version == transform_change_generation(),
               "zero-capacity batch reserves a fresh version for each write");
    }

    // 48. Batched Transform P/R/S dirtying: non-adjacent P/R/S bindings per bone are grouped at bind time
    //     so mark_transform_changed_from_animator() runs ONCE per dirty bone per frame (with lazy world-cache parity).
    {
        auto make_trs_binding = [](const char* path, uint32_t attr, uint8_t curves, uint32_t fc) {
            anim::Binding b;
            b.path = path[0] ? h(path) : 0;
            b.type_id = 4;
            b.custom_type = anim::kCustomTransform;
            b.attribute = attr;
            b.curves = curves;
            b.first_curve = fc;
            return b;
        };
        auto d48 = std::make_shared<anim::ClipData>();
        // Unity muscle-clip ordering: all Positions, then all Rotations, then all Scales (non-adjacent per bone).
        uint32_t fc = 0;
        const char* bones[3] = {"b0", "b0/b1", "b0/b1/b2"};
        // Positions (3 curves each = 9)
        for (int bi = 0; bi < 3; ++bi) {
            d48->bindings.push_back(make_trs_binding(bones[bi], anim::kTransformPosition, 3, fc));
            add_streamed_curve(*d48, {{0.0f, float(bi)}, {1.0f, float(bi) + 10.0f}}, true);
            add_streamed_curve(*d48, {{0.0f, 0.0f}, {1.0f, 2.0f}}, true);
            add_streamed_curve(*d48, {{0.0f, 0.0f}, {1.0f, 3.0f}}, true);
            fc += 3;
        }
        // Rotations (4 curves each = 12): bone 1 stays constant identity while bones 0 & 2 rotate.
        for (int bi = 0; bi < 3; ++bi) {
            d48->bindings.push_back(make_trs_binding(bones[bi], anim::kTransformRotation, 4, fc));
            if (bi == 1) {
                add_streamed_curve(*d48, {{0.0f, 0.0f}, {1.0f, 0.0f}}, true);
                add_streamed_curve(*d48, {{0.0f, 0.0f}, {1.0f, 0.0f}}, true);
                add_streamed_curve(*d48, {{0.0f, 0.0f}, {1.0f, 0.0f}}, true);
                add_streamed_curve(*d48, {{0.0f, 1.0f}, {1.0f, 1.0f}}, true);
            } else {
                add_streamed_curve(*d48, {{0.0f, 0.0f}, {1.0f, 0.0f}}, true);
                add_streamed_curve(*d48, {{0.0f, 0.0f}, {1.0f, 0.70710678f}}, true);
                add_streamed_curve(*d48, {{0.0f, 0.0f}, {1.0f, 0.0f}}, true);
                add_streamed_curve(*d48, {{0.0f, 1.0f}, {1.0f, 0.70710678f}}, true);
            }
            fc += 4;
        }
        // Scales (3 curves each = 9)
        for (int bi = 0; bi < 3; ++bi) {
            d48->bindings.push_back(make_trs_binding(bones[bi], anim::kTransformScale, 3, fc));
            add_streamed_curve(*d48, {{0.0f, 1.0f}, {1.0f, 2.0f}}, true);
            add_streamed_curve(*d48, {{0.0f, 1.0f}, {1.0f, 1.5f}}, true);
            add_streamed_curve(*d48, {{0.0f, 1.0f}, {1.0f, 1.0f}}, true);
            fc += 3;
        }
        d48->normalize_streamed_sentinels();
        auto* c48 = make_clip("SkeletalTRS", 1.0f, true, d48);
        anim::StateMachine sm48;
        sm48.states = {state("Run", 0)};
        auto* ctrl48 = make_ctrl({c48}, {}, {sm48}, {anim::Layer{}});
        finalize_ctrl(ctrl48);

        auto* root48 = make_go("batched-trs-root", nullptr);
        auto* gb0 = make_go("b0", root48->transform());
        auto* gb1 = make_go("b1", gb0->transform());
        auto* gb2 = make_go("b2", gb1->transform());
        auto* a48 = new Animator();
        a48->controller = ctrl48;
        root48->add_component(a48);
        a48->ensure_initialized();

        // Frame 1: bind & populate initial pose, then warm world-pose cache on all bones.
        anim::update_one(a48, 0.1f);
        (void)gb0->transform()->position();
        (void)gb1->transform()->position();
        (void)gb2->transform()->position();

        const uint64_t v0_before = gb0->transform()->transform_version;

        // Frame 2: advance 0.25s so P+R+S all change on b0 & b2, and P+S change (R unchanged) on b1.
        // Because P/R/S are grouped per bone and dirtying is coalesced, transform_version must advance
        // by exactly one step per bone within the reserved generation range.
        anim::update_one(a48, 0.25f);
        const uint64_t v0_after = gb0->transform()->transform_version;
        const uint64_t v1_after = gb1->transform()->transform_version;
        const uint64_t v2_after = gb2->transform()->transform_version;
        expect(v0_after > v0_before && v1_after == v0_after + 1 && v2_after == v1_after + 1,
               "Batched TRS: P/R/S writes coalesce to exactly one mark_transform_changed_from_animator() per dirty bone");

        // Verify local AND lazy-cached world poses are freshly updated (not stale).
        const Vector3 expected_b0_pos{3.5f, 0.7f, 1.05f};
        expect(near(gb0->transform()->local_position.x, expected_b0_pos.x) &&
                   near(gb0->transform()->local_scale.x, 1.35f) &&
                   near(gb0->transform()->position().x, expected_b0_pos.x) &&
                   gb0->transform()->local_rotation.y > 0.1f &&
                   !near(gb2->transform()->position().x, 0.0f),
               "Batched TRS: local and lazy-cached world transforms reflect all coalesced P/R/S writes");

        // Also verify pooled SetActive(false)/SetActive(true) bind-cache reuse preserves batched grouping.
        player::set_active(root48, false);
        player::set_active(root48, true);
        anim::update_one(a48, 0.1f);
        const uint64_t pv0 = gb0->transform()->transform_version;
        anim::update_one(a48, 0.2f);
        expect(gb0->transform()->transform_version > pv0 &&
                   gb1->transform()->transform_version == gb0->transform()->transform_version + 1 &&
                   gb2->transform()->transform_version == gb1->transform()->transform_version + 1,
               "Batched TRS: AnimatorBindCache reactivation preserves per-bone TRS grouping");

        // Also verify script-barrier preservation (Kind::Active between P and R on same bone) and RectTransform target.
        {
            auto d_bar = std::make_shared<anim::ClipData>();
            uint32_t fc_b = 0;
            // Position(bar_bone), Active(toggle_child) [script barrier], Rotation(bar_bone),
            // plus RectTransform Position/Rotation/Scale on rt_child.
            d_bar->bindings.push_back(make_trs_binding("bar_bone", anim::kTransformPosition, 3, fc_b));
            add_streamed_curve(*d_bar, {{0.0f, 0.0f}, {1.0f, 4.0f}}, true);
            add_streamed_curve(*d_bar, {{0.0f, 0.0f}, {1.0f, 0.0f}}, true);
            add_streamed_curve(*d_bar, {{0.0f, 0.0f}, {1.0f, 0.0f}}, true);
            fc_b += 3;

            anim::Binding b_act;
            b_act.path = h("toggle_child");
            b_act.type_id = 1;  // GameObject
            b_act.custom_type = anim::kCustomNone;
            b_act.attribute = h("m_IsActive");
            b_act.curves = 1;
            b_act.first_curve = fc_b;
            d_bar->bindings.push_back(b_act);
            add_streamed_curve(*d_bar, {{0.0f, 1.0f}, {0.2f, 0.0f}, {0.5f, 1.0f}}, false);
            fc_b += 1;

            d_bar->bindings.push_back(make_trs_binding("bar_bone", anim::kTransformRotation, 4, fc_b));
            add_streamed_curve(*d_bar, {{0.0f, 0.0f}, {1.0f, 0.0f}}, true);
            add_streamed_curve(*d_bar, {{0.0f, 0.0f}, {1.0f, 0.70710678f}}, true);
            add_streamed_curve(*d_bar, {{0.0f, 0.0f}, {1.0f, 0.0f}}, true);
            add_streamed_curve(*d_bar, {{0.0f, 1.0f}, {1.0f, 0.70710678f}}, true);
            fc_b += 4;

            d_bar->bindings.push_back(make_trs_binding("rt_child", anim::kTransformPosition, 3, fc_b));
            add_streamed_curve(*d_bar, {{0.0f, 0.0f}, {1.0f, 8.0f}}, true);
            add_streamed_curve(*d_bar, {{0.0f, 0.0f}, {1.0f, 2.0f}}, true);
            add_streamed_curve(*d_bar, {{0.0f, 0.0f}, {1.0f, 0.0f}}, true);
            fc_b += 3;
            d_bar->bindings.push_back(make_trs_binding("rt_child", anim::kTransformRotation, 4, fc_b));
            add_streamed_curve(*d_bar, {{0.0f, 0.0f}, {1.0f, 0.0f}}, true);
            add_streamed_curve(*d_bar, {{0.0f, 0.0f}, {1.0f, 0.0f}}, true);
            add_streamed_curve(*d_bar, {{0.0f, 0.0f}, {1.0f, 0.70710678f}}, true);
            add_streamed_curve(*d_bar, {{0.0f, 1.0f}, {1.0f, 0.70710678f}}, true);
            fc_b += 4;
            d_bar->bindings.push_back(make_trs_binding("rt_child", anim::kTransformScale, 3, fc_b));
            add_streamed_curve(*d_bar, {{0.0f, 1.0f}, {1.0f, 3.0f}}, true);
            add_streamed_curve(*d_bar, {{0.0f, 1.0f}, {1.0f, 1.0f}}, true);
            add_streamed_curve(*d_bar, {{0.0f, 1.0f}, {1.0f, 1.0f}}, true);
            fc_b += 3;
            d_bar->normalize_streamed_sentinels();

            auto* c_bar = make_clip("BarrierAndRT", 1.0f, true, d_bar);
            anim::StateMachine sm_bar;
            sm_bar.states = {state("Run", 0)};
            auto* ctrl_bar = make_ctrl({c_bar}, {}, {sm_bar}, {anim::Layer{}});
            finalize_ctrl(ctrl_bar);

            auto* root_bar = make_go("batched-trs-barrier", nullptr);
            auto* g_bb = make_go("bar_bone", root_bar->transform());
            auto* g_tog = make_go("toggle_child", root_bar->transform());
            auto* g_rt = new GameObject();
            g_rt->name = "rt_child";
            auto* rtr = new RectTransform();
            g_rt->add_component(rtr);
            rtr->set_parent(root_bar->transform(), false);
            auto* a_bar = new Animator();
            a_bar->controller = ctrl_bar;
            root_bar->add_component(a_bar);
            a_bar->ensure_initialized();

            anim::update_one(a_bar, 0.1f);
            const uint64_t bb_v_before = g_bb->transform()->transform_version;
            anim::update_one(a_bar, 0.25f);  // t=0.35: bar_bone P changes, Active toggles 1->0, bar_bone R changes
            // Because Active is a script barrier between P and R, P flushes before Active and R flushes after -> 2 bumps.
            expect(g_bb->transform()->transform_version >= bb_v_before + 2 && !g_tog->active_self() &&
                       near(g_bb->transform()->local_position.x, 1.4f) && g_bb->transform()->local_rotation.y > 0.1f &&
                       near(rtr->local_position.x, 2.8f) && rtr->local_rotation.z > 0.1f && near(rtr->local_scale.x, 1.7f),
                   "Batched TRS: respects Active script barrier between P and R and handles RectTransform target");

            player::destroy_immediate(root_bar);
            retire_object(ctrl_bar);
            retire_object(c_bar);
        }

        player::destroy_immediate(root48);
        retire_object(ctrl48);
        retire_object(c48);
    }

    // 49. Chunked StreamedCursor + sentinel normalization: bit-exact parity across forward/backward/wrap/subset/non-finite seeks.
    {
        auto build_staggered_clip = [](bool normalize) {
            auto d = std::make_shared<anim::ClipData>();
            static_assert(anim::ClipData::StreamedCursor::kChunkSize == 4);
            constexpr uint32_t kCont = 67;  // partial final chunk
            constexpr uint32_t kDisc = 19;
            d->seg_begin.push_back(0);
            for (uint32_t c = 0; c < kCont; ++c) {
                if (c == 20) {
                    // Empty curve (b == e) inside chunk 5: must output 0.0f without caching invalid state.
                    d->seg_begin.push_back(uint32_t(d->segs.size()));
                    continue;
                }
                // Leading Unity -FLT_MAX sentinel
                d->segs.push_back({-FLT_MAX, 0.0f, 0.0f, 0.0f, float(c) * 0.25f - 3.0f});
                if (c == 33) {
                    // Curve with a negative first real keyframe after the -FLT_MAX sentinel.
                    d->segs.push_back({-0.5f, 0.2f, -0.4f, 1.25f, 2.5f});
                    d->segs.push_back({0.25f, -0.1f, 0.3f, 0.5f, 4.0f});
                    d->seg_begin.push_back(uint32_t(d->segs.size()));
                    continue;
                }
                // Staggered cubic Hermite keys so chunk 0 crosses keys at different times than chunks 1..4.
                const float phase = float(c / 16u) * 0.17f + float(c % 7u) * 0.013f;
                const int nkeys = (c == 35) ? 0 : 5;  // curve 35: sentinel-only constant curve
                for (int k = 0; k < nkeys; ++k) {
                    const float kt = phase + float(k) * 0.31f;
                    const float a = ((c % 3u) == 0 ? 0.5f : -0.35f) * float(k + 1);
                    const float b = 0.25f * float((c + k) % 5u) - 0.5f;
                    const float cv = 0.75f * float(k) - 0.2f * float(c % 4u);
                    const float dv = float(c) * 0.1f + float(k) * 1.25f;
                    d->segs.push_back({kt, a, b, cv, dv});
                    // Duplicate timestamp on curve 17 to test duplicate-key stability
                    if (c == 17 && k == 2) {
                        d->segs.push_back({kt, a * 0.5f, b + 1.0f, cv - 0.5f, dv + 2.0f});
                    }
                }
                d->seg_begin.push_back(uint32_t(d->segs.size()));
            }
            for (uint32_t j = 0; j < kDisc; ++j) {
                d->segs.push_back({-FLT_MAX, 0.0f, 0.0f, 0.0f, float(j)});
                const float base = 0.1f + float(j % 5u) * 0.07f;
                for (int k = 0; k < 4; ++k) {
                    d->segs.push_back({base + float(k) * 0.4f, 0.0f, 0.0f, 0.0f, float(j * 10u + uint32_t(k))});
                }
                d->seg_begin.push_back(uint32_t(d->segs.size()));
            }
            d->streamed_count = kCont + kDisc;
            d->continuous_streamed_count = kCont;
            d->start = 0.0f;
            d->stop = 2.0f;
            // Create 1-curve bindings so build_curve_subset can pick arbitrary subsets.
            for (uint32_t i = 0; i < d->streamed_count; ++i) {
                anim::Binding b;
                b.first_curve = i;
                b.curves = 1;
                d->bindings.push_back(b);
            }
            if (normalize) d->normalize_streamed_sentinels();
            return d;
        };

        for (int pass = 0; pass < 2; ++pass) {
            const bool norm = (pass == 1);
            auto clip = build_staggered_clip(norm);
            const uint32_t n = clip->streamed_count;
            std::vector<float> out(n + 3, 0.0f);
            anim::ClipData::StreamedCursor cursor;

            // Sequence covering: negative t before & after negative keyframe (-0.5), forward small steps
            // (chunk hits & single-chunk misses), exact duplicate key time, loop wrap back to 0,
            // backward steps, large jumps, and non-finite t.
            std::vector<float> times = {-0.75f, -0.5f, -0.25f, 0.0f, 0.01f, 0.02f, 0.05f, 0.15f, 0.20f, 0.35f, 0.50f,
                                        0.17f + 0.013f * 3.0f + 2.0f * 0.31f,  // exact duplicate key on curve 17
                                        0.85f, 1.25f, 1.75f, 2.5f,
                                        0.0f, 0.02f, 1.4f, 0.9f, 0.4f, 0.1f, -0.25f, -0.6f,
                                        -std::numeric_limits<float>::infinity(),
                                        std::numeric_limits<float>::infinity(),
                                        std::numeric_limits<float>::quiet_NaN(),
                                        0.6f, 0.61f};
            bool full_exact = true;
            for (float t : times) {
                clip->sample_dynamic(t, out.data(), &cursor);
                for (uint32_t i = 0; i < n; ++i) {
                    const float ref = clip->sample_curve(i, t);
                    if (std::isnan(ref)) {
                        if (!std::isnan(out[i])) full_exact = false;
                    } else if (out[i] != ref) {
                        full_exact = false;
                    }
                }
            }
            expect(full_exact && (!norm || clip->streamed_branchless),
                   norm ? "Chunked StreamedCursor (normalized): bit-exact parity across forward/backward/wrap/non-finite"
                        : "Chunked StreamedCursor (raw sentinels): bit-exact parity across forward/backward/wrap/non-finite");

            // Verify per-chunk isolation: when chunk 0 crosses a keyframe, chunk 12's interval remains valid
            // (chunk 5 has an empty curve so its chunk range intentionally stays uncached).
            clip->sample_dynamic(0.005f, out.data(), &cursor);
            const auto initial_offsets = cursor.offsets;
            const float c3_lo = cursor.chunks[12].valid_lo;
            const float c3_hi = cursor.chunks[12].valid_hi;
            // Advance past chunk 0's earliest key (0.013) while staying inside chunk 12's interval (< 0.51).
            clip->sample_dynamic(0.02f, out.data(), &cursor);
            expect(cursor.offsets[1] != initial_offsets[1] && cursor.offsets[0] == initial_offsets[0] &&
                       cursor.offsets[2] == initial_offsets[2] && cursor.offsets[3] == initial_offsets[3],
                   "a partial chunk miss advances only the expired lane");
            expect(cursor.chunks[12].valid_lo == c3_lo && cursor.chunks[12].valid_hi == c3_hi &&
                       0.02f >= c3_lo && 0.02f < c3_hi && cursor.chunks[5].valid_lo > cursor.chunks[5].valid_hi &&
                       out[20] == 0.0f,
                   norm ? "Chunked StreamedCursor (normalized): unrelated chunk stays cached and empty-curve chunk stays uncached"
                        : "Chunked StreamedCursor (raw sentinels): unrelated chunk stays cached and empty-curve chunk stays uncached");

            // Verify sample_subset_dynamic parity across the same seek sequence (spanning multiple subset chunks).
            std::vector<uint32_t> sub_bindings;
            for (uint32_t i = 0; i < n; i += 2) sub_bindings.push_back(i);  // 34 cont + 10 disc
            anim::ClipData::CurveSubset subset;
            clip->build_curve_subset(sub_bindings, subset);
            bool subset_exact = true;
            for (float t : times) {
                std::fill(out.begin(), out.end(), -999.0f);
                clip->sample_subset_dynamic(t, out.data(), subset, &cursor);
                for (uint32_t ci : subset.streamed_cont) {
                    const float ref = clip->sample_curve(ci, t);
                    if (std::isnan(ref) ? !std::isnan(out[ci]) : (out[ci] != ref)) subset_exact = false;
                }
                for (uint32_t ci : subset.streamed_disc) {
                    const float ref = clip->sample_curve(ci, t);
                    if (std::isnan(ref) ? !std::isnan(out[ci]) : (out[ci] != ref)) subset_exact = false;
                }
            }
            expect(subset_exact,
                   norm ? "Chunked StreamedCursor subset (normalized): bit-exact parity across seeks"
                        : "Chunked StreamedCursor subset (raw sentinels): bit-exact parity across seeks");
        }
    }

    // 50. CullingCache mid-frame verification: avoids full rebuild on ran_scripts when no camera changes,
    //     yet immediately detects mid-pass camera move, FOV change, and enable/disable.
    {
        auto* cam50_parent = make_go("cull50-cam-parent", nullptr);
        auto* cam50_go = make_go("cull50-cam", cam50_parent->transform());
        cam50_go->transform()->set_local_position({0.0f, 0.0f, -10.0f});
        auto* cam50 = new Camera();
        cam50->orthographic = false;
        cam50->field_of_view = 60.0f;
        cam50->near_clip = 0.1f;
        cam50->far_clip = 100.0f;
        cam50->culling_mask = 0xffffffffu;
        cam50_go->add_component(cam50);
        const int prev_sw = player::state.screen_width;
        const int prev_sh = player::state.screen_height;
        player::state.screen_width = 960;
        player::state.screen_height = 544;

        // Animator 1: fires an AnimationEvent every frame (ran_scripts == true).
        auto* c_ev = event_clip("Ev50", 1.0f, true, {{0.05f, "Ping50"}, {0.15f, "Ping50"}, {0.25f, "Ping50"},
                                                     {0.35f, "Ping50"}, {0.45f, "Ping50"}, {0.55f, "Ping50"},
                                                     {0.65f, "Ping50"}, {0.75f, "Ping50"}, {0.85f, "Ping50"},
                                                     {0.95f, "Ping50"}});
        anim::StateMachine sm_ev;
        sm_ev.states = {state("Run", 0)};
        auto* ctrl_ev = make_ctrl({c_ev}, {}, {sm_ev}, {anim::Layer{}});
        finalize_ctrl(ctrl_ev);
        auto* a_ev = make_animator("cull50-ev", ctrl_ev);

        // Animators 2 & 3: CullCompletely with visible SpriteRenderers at origin.
        auto d_mov = std::make_shared<anim::ClipData>();
        d_mov->bindings = {pos_binding("ch")};
        add_streamed_curve(*d_mov, {{0.0f, 0.0f}, {1.0f, 10.0f}}, true);
        add_streamed_curve(*d_mov, {{0.0f, 0.0f}}, false);
        add_streamed_curve(*d_mov, {{0.0f, 0.0f}}, false);
        d_mov->normalize_streamed_sentinels();
        auto* c_mov = make_clip("Mov50", 1.0f, true, d_mov);
        anim::StateMachine sm_mov;
        sm_mov.states = {state("Run", 0)};
        auto* ctrl_mov = make_ctrl({c_mov}, {}, {sm_mov}, {anim::Layer{}});
        finalize_ctrl(ctrl_mov);

        auto make_culled_anim = [&](const char* name, Transform*& out_ch) {
            auto* go = make_go(name, nullptr);
            go->transform()->set_local_position({0.0f, 0.0f, 0.0f});
            auto* ch = make_go("ch", go->transform());
            out_ch = ch->transform();
            auto* sr = new render::SpriteRenderer();
            sr->enabled = true;
            sr->sprite = sprite0;
            go->add_component(sr);
            auto* an = new Animator();
            an->culling_mode = 2;  // CullCompletely
            an->controller = ctrl_mov;
            go->add_component(an);
            an->ensure_initialized();
            return an;
        };
        Transform* ch2 = nullptr;
        Transform* ch3 = nullptr;
        auto* a_c2 = make_culled_anim("cull50-c2", ch2);
        auto* a_c3 = make_culled_anim("cull50-c3", ch3);

        // Warm up initial list build, then reset stats and run 3 frames where Animator 1 fires events
        // (ran_scripts == true) while no camera changes.
        anim::reset_culling_cache_stats();
        g_events = 0;
        anim::update(0.1f, 0.1f, 1.0f);
        anim::update(0.1f, 0.1f, 1.0f);
        anim::update(0.1f, 0.1f, 1.0f);
        const anim::CullingCacheStats st1 = anim::culling_cache_stats();
        expect(st1.camera_chain_walks <= 1, "unrelated animated bones leave camera ancestors cached");
        expect(g_events >= 3 && st1.list_rebuilds <= 1 && st1.frustum_rebuilds <= 1 && st1.cache_hits >= 5 &&
                   ch2->local_position.x > 2.5f && ch3->local_position.x > 2.5f,
               "CullingCache: ran_scripts with unchanged camera does not rebuild camera list or frustums");

        // Mid-pass camera mutation via event observer: move camera far away -> Animator 2 culled same frame!
        static Camera* s_cam50 = nullptr;
        static Transform* s_cam50_parent = nullptr;
        static int s_cam50_action = 0;
        s_cam50 = cam50;
        s_cam50_parent = cam50_parent->transform();
        s_cam50_action = 1;
        anim::set_event_observer_for_test([](GameObject*, const anim::Event& e) {
            on_event(nullptr, e);
            if (!s_cam50 || e.function != "Ping50") return;
            if (s_cam50_action == 1) {
                s_cam50->game_object->transform()->set_local_position({500.0f, 0.0f, -10.0f});
            } else if (s_cam50_action == 2) {
                s_cam50->enabled = false;
            } else if (s_cam50_action == 3) {
                s_cam50->field_of_view = 1.0f;
            } else if (s_cam50_action == 4) {
                s_cam50_parent->set_local_position({500.0f, 0.0f, 0.0f});
            } else if (s_cam50_action == 5) {
                player::set_active(s_cam50->game_object, false);
            }
        });

        const float ch2_before_move = ch2->local_position.x;
        const uint64_t list_before = anim::culling_cache_stats().list_rebuilds;
        const uint64_t frust_before = anim::culling_cache_stats().frustum_rebuilds;
        anim::update(0.1f, 0.1f, 1.0f);  // Ping50 moves camera to x=500 before a_c2 runs
        const anim::CullingCacheStats st_move = anim::culling_cache_stats();
        expect(near(ch2->local_position.x, ch2_before_move) && st_move.list_rebuilds == list_before &&
                   st_move.frustum_rebuilds == frust_before + 1 &&
                   st_move.camera_chain_walks == st1.camera_chain_walks + 1,
               "CullingCache: mid-pass camera Transform move rebuilds frustum once and culls same frame");

        // Move camera back, then disable camera mid-pass -> Animator 2 culled same frame without list rebuild!
        cam50_go->transform()->set_local_position({0.0f, 0.0f, -10.0f});
        s_cam50_action = 2;
        const float ch2_before_dis = ch2->local_position.x;
        anim::update(0.1f, 0.1f, 1.0f);  // Ping50 disables cam50 before a_c2 runs
        expect(near(ch2->local_position.x, ch2_before_dis) &&
                   anim::culling_cache_stats().list_rebuilds == list_before,
               "CullingCache: mid-pass Camera.enabled=false culls same frame without player::cameras() rebuild");

        // Re-enable camera, place a_c2 off-axis at x=5 so FOV=60 sees it, then narrow FOV to 1 deg mid-pass -> culled!
        cam50->enabled = true;
        a_c2->game_object->transform()->set_local_position({4.0f, 0.0f, 0.0f});
        s_cam50_action = 0;
        anim::update(0.1f, 0.1f, 1.0f);  // visible at FOV=60
        const float ch2_after_vis = ch2->local_position.x;
        s_cam50_action = 3;
        const uint64_t frust_before_fov = anim::culling_cache_stats().frustum_rebuilds;
        anim::update(0.1f, 0.1f, 1.0f);  // Ping50 narrows FOV to 1 deg before a_c2 runs
        expect(ch2_after_vis > ch2_before_dis && near(ch2->local_position.x, ch2_after_vis) &&
                   anim::culling_cache_stats().frustum_rebuilds == frust_before_fov + 1,
               "CullingCache: mid-pass Camera.fieldOfView change updates frustum and culls same frame");

        // Restore FOV & position, then move camera PARENT mid-pass -> frustum rebuilds and culls same frame!
        cam50->field_of_view = 60.0f;
        a_c2->game_object->transform()->set_local_position({0.0f, 0.0f, 0.0f});
        s_cam50_action = 0;
        anim::update(0.1f, 0.1f, 1.0f);
        const float ch2_before_pmove = ch2->local_position.x;
        const uint64_t frust_before_pmove = anim::culling_cache_stats().frustum_rebuilds;
        s_cam50_action = 4;
        anim::update(0.1f, 0.1f, 1.0f);  // Ping50 moves cam50_parent to x=500 before a_c2 runs
        expect(near(ch2->local_position.x, ch2_before_pmove) &&
                   anim::culling_cache_stats().list_rebuilds == list_before &&
                   anim::culling_cache_stats().frustum_rebuilds == frust_before_pmove + 1,
               "CullingCache: mid-pass camera parent Transform move rebuilds frustum and culls same frame");

        // Restore parent, then SetActive(false) on camera GameObject mid-pass -> culls same frame without list rebuild!
        cam50_parent->transform()->set_local_position({0.0f, 0.0f, 0.0f});
        s_cam50_action = 0;
        anim::update(0.1f, 0.1f, 1.0f);
        const float ch2_before_inact = ch2->local_position.x;
        s_cam50_action = 5;
        anim::update(0.1f, 0.1f, 1.0f);  // Ping50 deactivates cam50_go before a_c2 runs
        expect(ch2_before_inact > ch2_before_pmove && near(ch2->local_position.x, ch2_before_inact) &&
                   anim::culling_cache_stats().list_rebuilds == list_before,
               "CullingCache: mid-pass camera GameObject SetActive(false) culls same frame without list rebuild");

        // Detached camera edge case: new Camera() not yet attached during frame -> later add_component attaches it.
        player::set_active(cam50_go, false);
        auto* detached_cam = new Camera();
        detached_cam->orthographic = true;
        detached_cam->orthographic_size = 10.0f;
        detached_cam->culling_mask = 0xffffffffu;
        s_cam50_action = 0;
        const float ch2_before_det = ch2->local_position.x;
        anim::update(0.1f, 0.1f, 1.0f);  // detached_cam filtered out -> has_unattached=true, a_c2 culled
        auto* det_go = make_go("cull50-det-cam", nullptr);
        det_go->add_component(detached_cam);  // attaches without bumping class_generation(Camera)
        anim::update(0.1f, 0.1f, 1.0f);  // has_unattached forces list rebuild -> a_c2 now visible and advances!
        expect(ch2->local_position.x > ch2_before_det,
               "CullingCache: detached Camera attached later is picked up on next verify");

        // Coplanar sprites still animate. Changing the render target must update
        // the cached horizontal extent even when the camera stays stationary.
        auto* target = new render::RenderTexture();
        target->width = 400;
        target->height = 100;
        a_c2->game_object->transform()->set_local_position({25, 0, 0});
        auto check_visible = [&](bool visible, const char* message) {
            const float before = ch2->local_position.x;
            anim::update(0.1f, 0.1f, 1.0f);
            expect(!near(before, ch2->local_position.x) == visible, message);
        };
        check_visible(false, "ortho: outside screen");
        detached_cam->aspect = 4;
        check_visible(true, "ortho: explicit aspect widens view");
        detached_cam->aspect = 0;
        check_visible(false, "ortho: restore screen aspect");
        detached_cam->target_texture = target;
        check_visible(true, "ortho: attach wide target");
        target->width = 100;
        check_visible(false, "ortho: resize target");
        target->height = 25;
        check_visible(true, "ortho: resize height");
        detached_cam->target_texture = nullptr;
        check_visible(false, "ortho: detach target");
        detached_cam->orthographic_size = 0;
        check_visible(true, "ortho: zero size fails open");
        detached_cam->orthographic_size = -1;
        check_visible(true, "ortho: negative size fails open");
        detached_cam->orthographic_size = 10;
        detached_cam->far_clip = detached_cam->near_clip;
        check_visible(false, "ortho: coincident depth planes preserve side culling");
        detached_cam->target_texture = target;
        check_visible(true, "ortho: reattach wide target");
        retire_object(target);
        check_visible(false, "ortho: retired target restores screen aspect");
        detached_cam->target_texture = nullptr;

        anim::set_event_observer_for_test(on_event);
        player::state.screen_width = prev_sw;
        player::state.screen_height = prev_sh;
        player::destroy_immediate(det_go);
        player::destroy_immediate(a_c3->game_object);
        player::destroy_immediate(a_c2->game_object);
        player::destroy_immediate(a_ev->game_object);
        player::destroy_immediate(cam50_parent);
        retire_object(ctrl_mov);
        retire_object(c_mov);
        retire_object(ctrl_ev);
        retire_object(c_ev);
    }

    // 51. 2D Simple Directional BlendTree precomputed trig: exact parity with unfinalized evaluation.
    {
        auto make_const_clip = [&](const char* name, float val) {
            auto d = std::make_shared<anim::ClipData>();
            d->bindings = {pos_binding("")};
            d->constants = {val, 0.0f, 0.0f};
            return make_clip(name, 1.0f, true, d);
        };
        auto* c_center = make_const_clip("S2D_C", 1.0f);
        auto* c_e = make_const_clip("S2D_E", 2.0f);
        auto* c_ne = make_const_clip("S2D_NE", 3.0f);
        auto* c_n = make_const_clip("S2D_N", 5.0f);
        auto* c_w = make_const_clip("S2D_W", 7.0f);
        auto* c_s = make_const_clip("S2D_S", 11.0f);

        auto build_s2d_ctrl = [&](bool do_finalize) {
            anim::BlendTree bt;
            anim::BlendNode root;
            root.type = anim::kBlendSimpleDirectional2D;
            root.param_x = h("MX");
            root.param_y = h("MY");
            root.children = {1, 2, 3, 4, 5, 6};
            root.positions = {{0.0f, 0.0f}, {1.0f, 0.0f}, {0.6f, 0.8f}, {0.0f, 1.0f}, {-1.0f, 0.0f}, {0.0f, -1.0f}};
            bt.nodes.push_back(root);
            for (uint32_t i = 0; i < 6; ++i) {
                anim::BlendNode leaf;
                leaf.clip_index = i;
                bt.nodes.push_back(leaf);
            }
            anim::State st;
            st.name_hash = h("Move");
            st.full_path_hash = h("Base Layer.Move");
            st.blend_tree_index = {0};
            st.blend_trees.push_back(bt);
            anim::StateMachine sm;
            sm.states = {st};
            auto* c = make_ctrl({c_center, c_e, c_ne, c_n, c_w, c_s},
                                {{h("MX"), anim::kParamFloat, 0.0f}, {h("MY"), anim::kParamFloat, 0.0f}}, {sm},
                                {anim::Layer{}});
            if (do_finalize) finalize_ctrl(c);
            return c;
        };

        auto* ctrl_fin = build_s2d_ctrl(true);
        auto* ctrl_raw = build_s2d_ctrl(false);
        const anim::BlendNode& fn = ctrl_fin->data->state_machines[0].states[0].blend_trees[0].nodes[0];
        expect(fn.simple2d_center == 0 && fn.simple2d_angles.size() == 6,
               "Simple2D BlendTree: finalize() precomputes center index and child angles");

        auto* a_fin = make_animator("s2d-fin", ctrl_fin);
        auto* a_raw = make_animator("s2d-raw", ctrl_raw);
        const std::pair<float, float> probes[] = {{0.0f, 0.0f},   {1.0f, 0.0f},   {0.5f, 0.0f},
                                                  {0.8f, 0.4f},   {0.3f, 0.9f},   {-0.5f, 0.5f},
                                                  {-0.7f, -0.7f}, {0.4f, -0.6f},  {2.0f, -1.0f}};
        bool s2d_exact = true;
        for (const auto& [mx, my] : probes) {
            anim::set_float(a_fin, int32_t(h("MX")), mx);
            anim::set_float(a_fin, int32_t(h("MY")), my);
            anim::set_float(a_raw, int32_t(h("MX")), mx);
            anim::set_float(a_raw, int32_t(h("MY")), my);
            anim::update_one(a_fin, 0.016f);
            anim::update_one(a_raw, 0.016f);
            if (a_fin->game_object->transform()->local_position.x != a_raw->game_object->transform()->local_position.x)
                s2d_exact = false;
        }
        expect(s2d_exact, "Simple2D BlendTree: precomputed trig matches unfinalized evaluation bit-for-bit");

        player::destroy_immediate(a_fin->game_object);
        player::destroy_immediate(a_raw->game_object);
        retire_object(ctrl_fin);
        retire_object(ctrl_raw);
        retire_object(c_center);
        retire_object(c_e);
        retire_object(c_ne);
        retire_object(c_n);
        retire_object(c_w);
        retire_object(c_s);
    }

    // 53. Demand-loaded AnimationClip API: synthetic clips (!source) return data immediately and
    // retired clips never reload even if source was populated.
    {
        auto* c_null = new AnimationClip();
        expect(!c_null->source && !c_null->ensure_bindings() && !c_null->ensure_curves(),
               "demand-load: empty synthetic clip returns null data immediately");

        auto d48 = std::make_shared<anim::ClipData>();
        d48->bindings = {pos_binding("")};
        d48->constants = {3.0f, 4.0f, 5.0f};
        auto* c_syn = make_clip("Syn48", 1.0f, false, d48);
        expect(d48->curves_loaded.load(std::memory_order_relaxed),
               "demand-load: synthetic ClipData defaults curves_loaded=true");
        expect(c_syn->ensure_bindings().get() == d48.get() && c_syn->ensure_curves().get() == d48.get() &&
                   c_syn->ensure_data().get() == d48.get(),
               "demand-load: synthetic clip ensure_bindings/ensure_curves/ensure_data return data unchanged");

        // Retiring a clip drops data and prevents reload even when source is non-empty.
        c_syn->source.file = reinterpret_cast<serialize::SerializedFile*>(uintptr_t(0x1000));
        c_syn->source.path_id = 42;
        retire_object(c_syn);
        expect(!c_syn->data && !c_syn->ensure_bindings() && !c_syn->ensure_curves(),
               "demand-load: retired clip never reloads from source");

        retire_object(c_null);
    }

    // 54. Animator culling & FastClipMap optimizations:
    //     54a: CullUpdateTransforms + apply_root_motion=true with NO Kind::Root curves takes the cull_visual
    //          fast path off-screen (skips transform writes while still advancing state and firing events),
    //          and disables the bypass as soon as an AnimatorOverrideController introduces a Kind::Root clip.
    //     54b: RendererBoundCache invalidates when an ancestor Transform moves even when child transform_version
    //          is higher than the ancestor's, and catches SkinnedMeshRenderer custom_bounds updates.
    //     54c: All-constant clips hit time-invariant same_pose/whole_skip as t advances across frames.
    {
        // Camera at (0, 0, -10) looking +Z with narrow orthographic box around origin.
        GameObject* cam_go = make_go("cull54-cam", nullptr);
        cam_go->transform()->set_local_position({0.0f, 0.0f, -10.0f});
        auto* cam54 = new Camera();
        cam54->orthographic = true;
        cam54->orthographic_size = 5.0f;
        cam54->culling_mask = 0xffffffffu;
        cam_go->add_component(cam54);
        player::state.screen_width = 960;
        player::state.screen_height = 544;

        // Off-screen parent -> child hierarchy (x = 500 is well outside ortho half-width ~8.8).
        GameObject* p54 = make_go("cull54-parent", nullptr);
        p54->transform()->set_local_position({500.0f, 0.0f, 0.0f});
        GameObject* r54 = make_go("cull54-root", p54->transform());
        GameObject* bone54 = make_go("bone", r54->transform());
        bone54->transform()->set_local_position({0.0f, 0.0f, 0.0f});

        // Attach a SkinnedMeshRenderer with custom_bounds (1x1x1 around origin).
        auto* smr54 = new render::SkinnedMeshRenderer();
        smr54->set_custom_bounds({0.0f, 0.0f, 0.0f}, {1.0f, 1.0f, 1.0f});
        bone54->add_component(smr54);

        // Clip A: animates bone position (NO Kind::Root curve).
        auto d_bone = std::make_shared<anim::ClipData>();
        add_streamed_curve(*d_bone, {{0.0f, 1.0f}, {1.0f, 11.0f}}, true);
        add_streamed_curve(*d_bone, {{0.0f, 0.0f}, {1.0f, 0.0f}}, false);
        add_streamed_curve(*d_bone, {{0.0f, 0.0f}, {1.0f, 0.0f}}, false);
        d_bone->bindings = {pos_binding("bone")};
        auto* c_bone = make_clip("Cull54Bone", 1.0f, true, d_bone);

        // Clip B: animates root position (HAS Kind::Root curve when apply_root_motion == true).
        auto d_root = std::make_shared<anim::ClipData>();
        add_streamed_curve(*d_root, {{0.0f, 0.0f}, {1.0f, 10.0f}}, true);
        add_streamed_curve(*d_root, {{0.0f, 0.0f}, {1.0f, 0.0f}}, false);
        add_streamed_curve(*d_root, {{0.0f, 0.0f}, {1.0f, 0.0f}}, false);
        d_root->bindings = {pos_binding("")};
        auto* c_root = make_clip("Cull54Root", 1.0f, true, d_root);

        anim::StateMachine sm54;
        sm54.states = {state("Idle", 0)};
        auto* ctrl54 = make_ctrl({c_bone}, {}, {sm54}, {anim::Layer{}});
        finalize_ctrl(ctrl54);

        auto* ov54 = new RuntimeAnimatorController();
        ov54->base_controller = ctrl54;

        auto* a54 = new Animator();
        a54->controller = ov54;
        a54->culling_mode = 1;       // CullUpdateTransforms
        a54->apply_root_motion = true;
        r54->add_component(a54);
        a54->ensure_initialized();

        // 54a-i: Off-screen with apply_root_motion=true and 0 Kind::Root slots: bone is NOT written,
        //        delta_position stays zero, and state time still advances.
        anim::update_one(a54, 0.25f);
        expect(near(bone54->transform()->local_position.x, 0.0f),
               "cull54a: off-screen CullUpdateTransforms with apply_root_motion=true and no Kind::Root skips bone write");
        expect(near(anim::delta_position(a54).x, 0.0f),
               "cull54a: off-screen no-root-curve delta_position is zero");

        // 54a-ii: Mutating AnimatorOverrideController to introduce a Kind::Root clip immediately breaks the
        //         bypass so root motion runs even while still off-screen.
        ov54->overrides.set_override(c_bone, c_root);
        anim::update_one(a54, 0.25f);
        expect(anim::delta_position(a54).x > 1.0f,
               "cull54a: override introducing Kind::Root disables no-root bypass and applies root motion off-screen");
        ov54->overrides.set_override(c_bone, nullptr);

        // 54b: Bump bone54 transform_version above parent p54, then move parent p54 back into view (x=0).
        //      RendererBoundCache must notice the ancestor movement and evaluate bone writes on-screen.
        for (int k = 0; k < 5; ++k) bone54->transform()->set_local_position({0.0f, float(k) * 0.01f, 0.0f});
        anim::update_one(a54, 0.1f);  // populates RendererBoundCache while still off-screen
        p54->transform()->set_local_position({0.0f, 0.0f, 0.0f});  // ancestor ver < child ver
        anim::update_one(a54, 0.1f);
        expect(bone54->transform()->local_position.x > 0.5f,
               "cull54b: RendererBoundCache detects ancestor move even when child transform_version > parent");

        // Move back off-screen, then expand SkinnedMeshRenderer custom_bounds to cover camera at origin.
        p54->transform()->set_local_position({500.0f, 0.0f, 0.0f});
        bone54->transform()->set_local_position({0.0f, 0.0f, 0.0f});
        anim::update_one(a54, 0.1f);
        expect(near(bone54->transform()->local_position.x, 0.0f),
               "cull54b: off-screen again after moving parent away");
        smr54->set_custom_bounds({-500.0f, 0.0f, 0.0f}, {5.0f, 5.0f, 5.0f});
        anim::update_one(a54, 0.1f);
        expect(bone54->transform()->local_position.x > 0.5f,
               "cull54b: RendererBoundCache detects SkinnedMeshRenderer custom_bounds change");

        for (auto* renderer : {static_cast<render::Renderer*>(smr54),
                               static_cast<render::Renderer*>(new render::MeshRenderer())}) {
            if (renderer != smr54) {
                smr54->enabled = false;
                bone54->add_component(renderer);
                anim::rebind(a54);
            }
            renderer->set_custom_bounds({}, {});
            bone54->transform()->set_local_position({});
            anim::update_one(a54, 0.1f);
            expect(bone54->transform()->local_position.x > 0.5f,
                   "ortho: zero-extent mesh bounds cannot reject an Animator");
        }

        // 54c: All-constant clip hits time-invariant same_pose / whole_skip across advancing t.
        auto d_const = std::make_shared<anim::ClipData>();
        d_const->bindings = {pos_binding("bone")};
        d_const->constants = {4.0f, 5.0f, 6.0f};
        auto* c_const = make_clip("Cull54Const", 1.0f, true, d_const);
        auto* ctrl54c = make_ctrl({c_const}, {}, {sm54}, {anim::Layer{}});
        finalize_ctrl(ctrl54c);
        GameObject* r54c = make_go("cull54c-root", nullptr);
        GameObject* b54c = make_go("bone", r54c->transform());
        auto* a54c = new Animator();
        a54c->controller = ctrl54c;
        a54c->apply_root_motion = true;  // also tests single_unmasked fast path with apply_root_motion=true, 0 root slots
        r54c->add_component(a54c);
        a54c->ensure_initialized();
        anim::set_skip_unchanged_for_test(1);
        anim::update_one(a54c, 0.1f);  // t=0.1
        expect(near(b54c->transform()->local_position.x, 4.0f), "cull54c: first frame writes constant pos");
        anim::reset_skip_write_stats();
        anim::update_one(a54c, 0.15f);  // t=0.25 (advancing t, all-constant clip)
        {
            const anim::SkipWriteStats st = anim::skip_write_stats();
            expect(st.whole_skipped_animators == 1 && st.slot_written == 0,
                   "cull54c: all-constant clip hits time-invariant whole-Animator O(1) skip as t advances");
        }

        // 54d: MeshRenderer watched-mesh second mutation invalidates RendererBoundCache, and late override
        //      adding both root + new non-root slots refreshes rt->slots.data() without UAF.
        {
            GameObject* p54d = make_go("cull54d-parent", nullptr);
            p54d->transform()->set_local_position({500.0f, 0.0f, 0.0f});
            GameObject* r54d = make_go("cull54d-root", p54d->transform());
            GameObject* m54d = make_go("meshchild", r54d->transform());
            GameObject* extra54d = make_go("extrabone", r54d->transform());
            auto* mesh54d = new render::Mesh();
            mesh54d->center = {0.0f, 0.0f, 0.0f};
            mesh54d->extents = {1.0f, 1.0f, 1.0f};
            mesh54d->changed();
            auto* mf54d = new render::MeshFilter();
            mf54d->shared_mesh = mesh54d;
            auto* mr54d = new render::MeshRenderer();
            m54d->add_component(mf54d);
            m54d->add_component(mr54d);

            auto d_m_base = std::make_shared<anim::ClipData>();
            d_m_base->bindings = {pos_binding("meshchild")};
            d_m_base->constants = {3.0f, 0.0f, 0.0f};
            auto* c_m_base = make_clip("Cull54dBase", 1.0f, true, d_m_base);

            // Override clip adds both Kind::Root and a brand-new child slot (forces rt->slots reallocation).
            auto d_m_ov = std::make_shared<anim::ClipData>();
            add_streamed_curve(*d_m_ov, {{0.0f, 0.0f}, {1.0f, 10.0f}}, true);
            add_streamed_curve(*d_m_ov, {{0.0f, 0.0f}, {1.0f, 0.0f}}, false);
            add_streamed_curve(*d_m_ov, {{0.0f, 0.0f}, {1.0f, 0.0f}}, false);
            d_m_ov->bindings = {pos_binding(""), pos_binding("extrabone")};
            d_m_ov->bindings[0].first_curve = 0;
            d_m_ov->bindings[1].first_curve = 3;
            d_m_ov->constants = {7.0f, 8.0f, 9.0f};
            auto* c_m_ov = make_clip("Cull54dOv", 1.0f, true, d_m_ov);

            auto* ctrl54d = make_ctrl({c_m_base}, {}, {sm54}, {anim::Layer{}});
            finalize_ctrl(ctrl54d);
            auto* ov54d = new RuntimeAnimatorController();
            ov54d->base_controller = ctrl54d;

            auto* a54d = new Animator();
            a54d->controller = ov54d;
            a54d->culling_mode = 1;
            a54d->apply_root_motion = true;
            r54d->add_component(a54d);
            a54d->ensure_initialized();

            // Off-screen initially; populate cache, do a 1st mesh mutation (still off-screen),
            // then a 2nd mutation expanding bounds into the camera frustum.
            anim::update_one(a54d, 0.1f);
            expect(near(m54d->transform()->local_position.x, 0.0f), "cull54d: off-screen before mesh edit");
            mesh54d->extents = {2.0f, 2.0f, 2.0f};
            mesh54d->changed();  // 1st mutation sets cull_dynamic_ = true
            anim::update_one(a54d, 0.1f);
            expect(near(m54d->transform()->local_position.x, 0.0f), "cull54d: still off-screen after 1st edit");
            mesh54d->center = {-500.0f, 0.0f, 0.0f};
            mesh54d->extents = {5.0f, 5.0f, 5.0f};
            mesh54d->changed();  // 2nd mutation must invalidate via mesh->revision()
            anim::update_one(a54d, 0.1f);
            expect(near(m54d->transform()->local_position.x, 3.0f),
                   "cull54d: RendererBoundCache detects 2nd mutation on dynamic Mesh");

            // The original clip only animated a child. The first sample after a
            // late override must find MotionT before binding any new slots.
            auto travel = std::make_shared<anim::ClipData>();
            add_streamed_curve(*travel, {{0.f, 0.f}, {1.f, 4.f}}, true);
            travel->bindings.push_back({0, 0, int(ClassID::Animator), anim::kCustomAnimatorMuscle});
            auto* moving = make_clip("LateTravel", 1, true, travel);
            ov54d->overrides.set_override(c_m_base, moving);
            anim::update_one(a54d, .25f);
            expect(near(anim::delta_position(a54d).x, 1.f),
                   "cull54d: first update of a late MotionT override extracts motion");

            // Late override with both root + new non-root slot writes extrabone cleanly and applies root motion.
            ov54d->overrides.set_override(c_m_base, c_m_ov);
            anim::update_one(a54d, 0.25f);
            expect(anim::delta_position(a54d).x > 1.0f && near(extra54d->transform()->local_position.x, 7.0f),
                   "cull54d: late override adding root + new non-root slot succeeds without stale slot_data");

            player::destroy_immediate(p54d);
            retire_object(ov54d);
            retire_object(ctrl54d);
            retire_object(moving);
            retire_object(c_m_ov);
            retire_object(c_m_base);
            retire_object(mesh54d);
            flush_graveyard();
        }

        // Engine Review M2: CullCompletely must detect mid-pass Camera projection changes
        // (field_of_view / orthographic_size animated by another Animator, which bump
        // canvas_drive_generation() without bumping transform_change_generation()).
        {
            GameObject* cam_m2_go = make_go("CamM2", nullptr);
            cam_m2_go->transform()->local_position = {0.0f, 0.0f, -10.0f};
            auto* cam_m2 = new Camera();
            cam_m2->orthographic = false;
            cam_m2->aspect = 1.0f;
            cam_m2->field_of_view = 10.0f;  // narrow initial frustum: x=4 at z=0 is outside (~tan(5deg)*10 ~ 0.87)
            cam_m2->near_clip = 0.1f;
            cam_m2->far_clip = 100.0f;
            cam_m2->culling_mask = ~0u;
            cam_m2_go->add_component(cam_m2);

            // Disable the outer cam_go so only cam_m2 determines visibility.
            player::set_active(cam_go, false);

            // Animator 1 (AlwaysAnimate): animates Camera.field_of_view from 10 -> 100 deg.
            auto fov_clip_data = std::make_shared<anim::ClipData>();
            add_streamed_curve(*fov_clip_data, {{0.0f, 100.0f}, {1.0f, 100.0f}}, true);
            fov_clip_data->bindings.push_back({0, h("field of view"), int(ClassID::Camera), 0});
            auto* fov_clip = make_clip("WidenFov", 1.0f, true, fov_clip_data);
            auto* fov_ctrl = make_ctrl({fov_clip}, {}, {sm54}, {anim::Layer{}});
            finalize_ctrl(fov_ctrl);
            auto* fov_anim = new Animator();
            fov_anim->controller = fov_ctrl;
            fov_anim->culling_mode = 0;  // AlwaysAnimate
            cam_m2_go->add_component(fov_anim);
            fov_anim->ensure_initialized();

            // Animator 2 (CullCompletely): renderer sits at x=4, z=0 (outside 10 deg FOV, inside 100 deg FOV).
            GameObject* m2_target = make_go("M2Target", nullptr);
            m2_target->transform()->local_position = {4.0f, 0.0f, 0.0f};
            auto* m2_mesh = new render::Mesh();
            m2_mesh->center = {0, 0, 0};
            m2_mesh->extents = {0.2f, 0.2f, 0.2f};
            auto* m2_mf = new render::MeshFilter();
            m2_mf->shared_mesh = m2_mesh;
            auto* m2_mr = new render::MeshRenderer();
            m2_target->add_component(m2_mf);
            m2_target->add_component(m2_mr);

            GameObject* m2_child = make_go("M2Child", m2_target->transform());
            auto m2_move_data = std::make_shared<anim::ClipData>();
            m2_move_data->bindings = {pos_binding("M2Child")};
            m2_move_data->constants = {5.0f, 0.0f, 0.0f};
            auto* m2_move_clip = make_clip("M2Move", 1.0f, true, m2_move_data);
            auto* m2_ctrl = make_ctrl({m2_move_clip}, {}, {sm54}, {anim::Layer{}});
            finalize_ctrl(m2_ctrl);
            auto* m2_anim = new Animator();
            m2_anim->controller = m2_ctrl;
            m2_anim->culling_mode = 2;  // CullCompletely
            m2_target->add_component(m2_anim);
            m2_anim->ensure_initialized();

            // Prime CullingCache while camera FOV is still narrow (10 deg): m2_anim must be culled.
            player::set_behaviour_enabled(fov_anim, false);
            anim::update(0.1f, 0.1f, 1.0f);
            expect(near(m2_child->transform()->local_position.x, 0.0f),
                   "cull M2: target culled under narrow 10 deg FOV");

            // Now enable fov_anim (created before m2_anim, so it runs first in the SAME update pass)
            // and widen FOV to 100 deg without moving any Transform.
            player::set_behaviour_enabled(fov_anim, true);
            anim::update(0.1f, 0.1f, 1.0f);
            expect(near(cam_m2->field_of_view, 100.0f), "cull M2: camera FOV animated to 100 deg");
            expect(near(m2_child->transform()->local_position.x, 5.0f),
                   "cull M2: CullCompletely observes mid-pass animated FOV change on CullingCache hit");

            // Also verify orthographicSize widening mid-pass without moving any Transform.
            cam_m2->orthographic = true;
            cam_m2->orthographic_size = 1.0f;
            bump_canvas_drive_generation();
            m2_child->transform()->set_local_position({0.0f, 0.0f, 0.0f});
            player::set_behaviour_enabled(fov_anim, false);
            anim::update(0.1f, 0.1f, 1.0f);
            expect(near(m2_child->transform()->local_position.x, 0.0f),
                   "cull M2: target culled under small orthographic_size=1");

            auto ortho_clip_data = std::make_shared<anim::ClipData>();
            add_streamed_curve(*ortho_clip_data, {{0.0f, 10.0f}, {1.0f, 10.0f}}, true);
            ortho_clip_data->bindings.push_back({0, h("orthographic size"), int(ClassID::Camera), 0});
            auto* ortho_clip = make_clip("WidenOrtho", 1.0f, true, ortho_clip_data);
            auto* ortho_ctrl = make_ctrl({ortho_clip}, {}, {sm54}, {anim::Layer{}});
            finalize_ctrl(ortho_ctrl);
            fov_anim->controller = ortho_ctrl;
            anim::rebind(fov_anim);
            player::set_behaviour_enabled(fov_anim, true);
            anim::update(0.1f, 0.1f, 1.0f);
            expect(near(cam_m2->orthographic_size, 10.0f), "cull M2: orthographic_size animated to 10");
            expect(near(m2_child->transform()->local_position.x, 5.0f),
                   "cull M2: CullCompletely observes mid-pass animated orthographic_size change");

            player::set_active(cam_go, true);
            player::destroy_immediate(m2_target);
            player::destroy_immediate(cam_m2_go);
            retire_object(ortho_ctrl);
            retire_object(ortho_clip);
            retire_object(m2_ctrl);
            retire_object(m2_move_clip);
            retire_object(fov_ctrl);
            retire_object(fov_clip);
            retire_object(m2_mesh);
            flush_graveyard();
        }

        player::destroy_immediate(r54c);
        player::destroy_immediate(p54);
        player::destroy_immediate(cam_go);
        retire_object(ctrl54c);
        retire_object(c_const);
        retire_object(ov54);
        retire_object(ctrl54);
        retire_object(c_root);
        retire_object(c_bone);
        flush_graveyard();
    }

    delete move;
    delete a;
    delete ctrl;
    delete run;
    delete idle;
    delete sprite1;
    delete sprite0;
    delete body;
    delete root;
    flush_graveyard();

    // Non-blocking #6: AnimationClip Event::object_instance_id keeps referenced persistent asset alive across
    //                  UnloadUnusedAssets(). Run after outer test fixtures are freed so no raw pointers remain.
    {
        GameObject* ev_go = make_go("legacy-ev-reach", nullptr);
        auto* ev_anim = new Animation();
        ev_anim->play_automatically = false;
        ev_go->add_component(ev_anim);

        auto* kept_asset = new AnimationClip();
        kept_asset->persistent_asset = true;
        kept_asset->name = "EvKeptAsset";
        const int32_t kept_id = kept_asset->instance_id;

        auto* unused_asset = new AnimationClip();
        unused_asset->persistent_asset = true;
        unused_asset->name = "EvUnusedAsset";
        const int32_t unused_id = unused_asset->instance_id;

        auto* holder_clip = new AnimationClip();
        holder_clip->legacy = true;
        holder_clip->name = "EvHolder";
        anim::Event ev{};
        ev.time = 0.1f;
        ev.function = "OnEv";
        ev.object_instance_id = kept_id;
        holder_clip->add_event(ev);
        ev_anim->add_clip(holder_clip, "EvHolder");

        player::unload_unused_assets();
        expect(find_object(kept_id) != nullptr && !kept_asset->is_destroyed() &&
                   find_object(unused_id) == nullptr,
               "AnimationClip: Event::object_instance_id keeps referenced persistent asset alive across UnloadUnusedAssets");

        player::destroy_immediate(ev_go);
        retire_object(holder_clip);
        retire_object(kept_asset);
        flush_graveyard();
    }

    test_audiosource_light_and_playback_time();
    test_recorder_playback_icalls();

    // SpriteRenderer bounds caching + kQuietTransform O(1) fast path + CullingCam custom matrix caching.
    {
        const int prev_sw = player::state.screen_width;
        const int prev_sh = player::state.screen_height;
        player::state.screen_width = 1000;
        player::state.screen_height = 1000;  // aspect = 1.0 -> ortho_size=5 sees [-5, 5] in X and Y

        auto* cam_go = make_go("SRCacheCam", nullptr);
        cam_go->transform()->set_local_position({0.0f, 0.0f, -10.0f});
        auto* cam = new Camera();
        cam->orthographic = true;
        cam->orthographic_size = 5.0f;
        cam->aspect = 1.0f;
        cam->near_clip = 0.1f;
        cam->far_clip = 100.0f;
        cam->culling_mask = 0xffffffffu;
        cam_go->add_component(cam);

        auto* sp_small = new render::Sprite();
        sp_small->pixels_per_unit = 100.0f;
        sp_small->rect = {0, 0, 100, 100};  // 1x1 world units, half-extent 0.5
        sp_small->pivot_norm = {0.5f, 0.5f};
        sp_small->recompute_bounds();

        auto* sp_big = new render::Sprite();
        sp_big->pixels_per_unit = 100.0f;
        sp_big->rect = {0, 0, 1200, 200};  // 12x2 world units, half-extent 6.0 in X
        sp_big->pivot_norm = {0.5f, 0.5f};
        sp_big->recompute_bounds();

        auto* sp_pivot = new render::Sprite();
        sp_pivot->pixels_per_unit = 100.0f;
        sp_pivot->rect = {0, 0, 400, 100};  // 4x1 world units, pivot at left edge -> center.x = +2, extents.x = 2
        sp_pivot->pivot_norm = {0.0f, 0.5f};
        sp_pivot->recompute_bounds();

        auto* sp_other = new render::Sprite();
        sp_other->pixels_per_unit = 100.0f;
        sp_other->rect = {0, 0, 100, 100};
        sp_other->pivot_norm = {0.5f, 0.5f};
        sp_other->recompute_bounds();

        auto clip_d = std::make_shared<anim::ClipData>();
        clip_d->bindings = {pos_binding("ch")};
        add_streamed_curve(*clip_d, {{0.0f, 0.0f}, {1.0f, 10.0f}}, true);
        add_streamed_curve(*clip_d, {{0.0f, 0.0f}}, false);
        add_streamed_curve(*clip_d, {{0.0f, 0.0f}}, false);
        clip_d->normalize_streamed_sentinels();
        auto* clip = make_clip("SRCacheClip", 1.0f, true, clip_d);
        anim::StateMachine sm;
        sm.states = {state("Run", 0)};
        auto* ctrl_sr = make_ctrl({clip}, {}, {sm}, {anim::Layer{}});
        finalize_ctrl(ctrl_sr);

        auto* parent_go = make_go("SRParent", nullptr);
        auto* sr_go = make_go("SRTarget", parent_go->transform());
        sr_go->transform()->set_local_position({20.0f, 0.0f, 0.0f});  // offscreen
        auto* ch_go = make_go("ch", sr_go->transform());
        auto* sr = new render::SpriteRenderer();
        sr->enabled = true;
        sr->sprite = sp_small;
        sr_go->add_component(sr);
        auto* an = new Animator();
        an->culling_mode = 2;  // CullCompletely
        an->controller = ctrl_sr;
        sr_go->add_component(an);
        an->ensure_initialized();

        auto* unrelated_go = make_go("UnrelatedMover", nullptr);
        auto* other_quiet_go = make_go("OtherQuiet", nullptr);
        other_quiet_go->transform()->world_cache_flags_ |= Transform::kTcacheWorldValid;
        other_quiet_go->transform()->mark_quiet_transform();

        // Warm-up bind + initial cache populate.
        anim::reset_culling_cache_stats();
        anim::update(0.1f, 0.1f, 1.0f);
        const anim::CullingCacheStats s0 = anim::culling_cache_stats();
        expect(near(ch_go->transform()->local_position.x, 0.0f) && s0.bounds_recomputes == 1,
               "SpriteRenderer cache: initial offscreen check computes bounds once");

        // Unchanged across 3 frames -> hits cache every frame, zero recomputes.
        anim::update(0.1f, 0.1f, 1.0f);
        anim::update(0.1f, 0.1f, 1.0f);
        anim::update(0.1f, 0.1f, 1.0f);
        const anim::CullingCacheStats s1 = anim::culling_cache_stats();
        expect(s1.bounds_recomputes == s0.bounds_recomputes && s1.bounds_cache_hits >= s0.bounds_cache_hits + 3,
               "SpriteRenderer cache: hits cache across unchanged frames without recompute");

        // Mark sr_go quiet (as SceneCull does), then move an UNRELATED transform -> hits O(1) quiet fast path!
        sr_go->transform()->world_cache_flags_ |= Transform::kTcacheWorldValid;
        expect(sr_go->transform()->mark_quiet_transform(), "SpriteRenderer cache: mark_quiet_transform succeeds");
        // First unrelated move verifies chain once and records quiet_tgen.
        unrelated_go->transform()->set_local_position({1.0f, 0.0f, 0.0f});
        anim::update(0.1f, 0.1f, 1.0f);
        const anim::CullingCacheStats sq0 = anim::culling_cache_stats();
        // Next unrelated move must hit O(1) bounds_quiet_hits!
        unrelated_go->transform()->set_local_position({2.0f, 0.0f, 0.0f});
        anim::update(0.1f, 0.1f, 1.0f);
        const anim::CullingCacheStats sq1 = anim::culling_cache_stats();
        expect(sq1.bounds_recomputes == sq0.bounds_recomputes && sq1.bounds_quiet_hits == sq0.bounds_quiet_hits + 1,
               "SpriteRenderer cache: O(1) quiet_transform hit skips chain walk when unrelated transform moves");

        // Moving ANOTHER quiet transform bumps quiet_transform_generation(), verifies chain once without recompute,
        // and re-arms quiet_tgen for the following frame.
        other_quiet_go->transform()->set_local_position({3.0f, 0.0f, 0.0f});
        anim::update(0.1f, 0.1f, 1.0f);
        const anim::CullingCacheStats sq2 = anim::culling_cache_stats();
        unrelated_go->transform()->set_local_position({4.0f, 0.0f, 0.0f});
        anim::update(0.1f, 0.1f, 1.0f);
        const anim::CullingCacheStats sq3 = anim::culling_cache_stats();
        expect(sq2.bounds_recomputes == sq1.bounds_recomputes && sq3.bounds_recomputes == sq1.bounds_recomputes &&
                   sq3.bounds_quiet_hits == sq2.bounds_quiet_hits + 1,
               "SpriteRenderer cache: other quiet transform invalidation verifies once without recompute and re-arms");

        // Parent move clears kQuietTransform and moves sr_go into view -> recomputes and advances immediately!
        parent_go->transform()->set_local_position({-20.0f, 0.0f, 0.0f});
        anim::update(0.1f, 0.1f, 1.0f);
        const anim::CullingCacheStats spm = anim::culling_cache_stats();
        expect(ch_go->transform()->local_position.x > 0.5f && spm.bounds_recomputes == sq3.bounds_recomputes + 1,
               "SpriteRenderer cache: parent move invalidates quiet cache, recomputes, and becomes visible");

        // Own transform move back offscreen -> recomputes and culls immediately!
        const float x_after_pm = ch_go->transform()->local_position.x;
        sr_go->transform()->set_local_position({30.0f, 0.0f, 0.0f});  // world x = 10, outside [-5, 5]
        anim::update(0.1f, 0.1f, 1.0f);
        const anim::CullingCacheStats som = anim::culling_cache_stats();
        expect(near(ch_go->transform()->local_position.x, x_after_pm) &&
                   som.bounds_recomputes == spm.bounds_recomputes + 1,
               "SpriteRenderer cache: own Transform move invalidates cache and culls immediately");

        // Sprite swap to wide sprite (center=10, half-extent=6 -> [4, 16] intersects [-5, 5]) -> becomes visible!
        sr->set_sprite(sp_big);
        anim::update(0.1f, 0.1f, 1.0f);
        const anim::CullingCacheStats ssw = anim::culling_cache_stats();
        expect(ch_go->transform()->local_position.x > x_after_pm + 0.5f &&
                   ssw.bounds_recomputes == som.bounds_recomputes + 1,
               "SpriteRenderer cache: Sprite swap invalidates cache and updates visibility");

        // Swap back to small sprite -> culls again.
        const float x_after_sw = ch_go->transform()->local_position.x;
        sr->set_sprite(sp_small);
        anim::update(0.1f, 0.1f, 1.0f);
        const anim::CullingCacheStats ssw2 = anim::culling_cache_stats();
        expect(near(ch_go->transform()->local_position.x, x_after_sw) &&
                   ssw2.bounds_recomputes == ssw.bounds_recomputes + 1,
               "SpriteRenderer cache: Sprite swap back to small sprite culls");

        // Unrelated Sprite::override_geometry bumps g_sprite_bounds_epoch, but sp_small's bounds_ver is unchanged
        // -> must NOT recompute sr's world bounds!
        const Vector2 uv_verts[4] = {{0, 0}, {100, 0}, {100, 100}, {0, 100}};
        const uint16_t uv_tris[6] = {0, 1, 2, 0, 2, 3};
        expect(sp_other->override_geometry(uv_verts, 4, uv_tris, 6), "SpriteRenderer cache: unrelated override_geometry");
        anim::update(0.1f, 0.1f, 1.0f);
        const anim::CullingCacheStats s_unrel_og = anim::culling_cache_stats();
        expect(s_unrel_og.bounds_recomputes == ssw2.bounds_recomputes &&
                   s_unrel_og.bounds_cache_hits >= ssw2.bounds_cache_hits + 1,
               "SpriteRenderer cache: unrelated Sprite::override_geometry hits cache via bounds_ver");

        // Override geometry on a wide-rect sprite: start tiny [550..650] (offscreen at x=10), then expand to
        // [0..1200] (half-extent 6.0 -> world [4, 16] intersects [-5, 5]) -> invalidates cache and becomes visible!
        auto* sp_og = new render::Sprite();
        sp_og->pixels_per_unit = 100.0f;
        sp_og->rect = {0, 0, 1200, 200};
        sp_og->pivot_norm = {0.5f, 0.5f};
        const Vector2 tiny_verts[4] = {{550, 50}, {650, 50}, {650, 150}, {550, 150}};
        const Vector2 big_verts[4] = {{0, 0}, {1200, 0}, {1200, 200}, {0, 200}};
        expect(sp_og->override_geometry(tiny_verts, 4, uv_tris, 6), "SpriteRenderer cache: sp_og tiny override_geometry");
        sr->set_sprite(sp_og);
        anim::update(0.1f, 0.1f, 1.0f);  // caches tiny offscreen bounds
        const anim::CullingCacheStats s_og0 = anim::culling_cache_stats();
        expect(near(ch_go->transform()->local_position.x, x_after_sw),
               "SpriteRenderer cache: tiny override_geometry stays offscreen");
        expect(sp_og->override_geometry(big_verts, 4, uv_tris, 6), "SpriteRenderer cache: sp_og wide override_geometry");
        anim::update(0.1f, 0.1f, 1.0f);
        const anim::CullingCacheStats s_og = anim::culling_cache_stats();
        expect(ch_go->transform()->local_position.x > x_after_sw + 0.5f &&
                   s_og.bounds_recomputes == s_og0.bounds_recomputes + 1,
               "SpriteRenderer cache: Sprite::override_geometry invalidates cache and updates visibility");
        sr->set_sprite(sp_small);
        retire_object(sp_og);

        // draw_mode / size / flip_x / flip_y invalidation.
        // Place at world x = 6.0 (just outside [-5, 5]).
        parent_go->transform()->set_local_position({0.0f, 0.0f, 0.0f});
        sr_go->transform()->set_local_position({6.0f, 0.0f, 0.0f});
        sr->set_sprite(sp_pivot);  // pivot_norm=(0,0.5), width=4 -> center.x=+2 -> world [6, 10], offscreen!
        sr->set_draw_mode(0);
        sr->set_flip_x(false);
        sr->set_flip_y(false);
        const float x_before_flip = ch_go->transform()->local_position.x;
        anim::update(0.1f, 0.1f, 1.0f);
        expect(near(ch_go->transform()->local_position.x, x_before_flip),
               "SpriteRenderer cache: off-pivot sprite at x=6 unflipped is offscreen");
        // flip_x flips center.x from +2 to -2 -> world [2, 6] intersects [-5, 5] -> visible!
        sr->set_flip_x(true);
        anim::update(0.1f, 0.1f, 1.0f);
        expect(ch_go->transform()->local_position.x > x_before_flip + 0.5f,
               "SpriteRenderer cache: flip_x invalidates cache and brings sprite into view");
        sr->set_flip_x(false);
        // Move to y=6, pivot_norm=(0.5, 0) -> center.y=+2 -> unflipped [6, 10] offscreen; flip_y -> [2, 6] visible!
        sp_pivot->rect = {0, 0, 100, 400};
        sp_pivot->pivot_norm = {0.5f, 0.0f};
        sp_pivot->recompute_bounds();
        sr_go->transform()->set_local_position({0.0f, 6.0f, 0.0f});
        const float x_before_flipy = ch_go->transform()->local_position.x;
        anim::update(0.1f, 0.1f, 1.0f);
        expect(near(ch_go->transform()->local_position.x, x_before_flipy),
               "SpriteRenderer cache: off-pivot sprite at y=6 unflipped is offscreen");
        sr->set_flip_y(true);
        anim::update(0.1f, 0.1f, 1.0f);
        expect(ch_go->transform()->local_position.x > x_before_flipy + 0.5f,
               "SpriteRenderer cache: flip_y invalidates cache and brings sprite into view");

        // draw_mode=1 (Sliced) + size invalidation at x=10, y=0.
        sr->set_flip_y(false);
        sr_go->transform()->set_local_position({10.0f, 0.0f, 0.0f});
        sr->set_sprite(sp_small);
        sp_small->positions.clear();
        sp_small->rect = {0, 0, 100, 100};
        sp_small->pivot_norm = {0.5f, 0.5f};
        sp_small->recompute_bounds();
        sr->set_draw_mode(0);
        sr->set_size({12.0f, 2.0f});  // ignored in Simple mode
        const float x_before_dm = ch_go->transform()->local_position.x;
        anim::update(0.1f, 0.1f, 1.0f);
        expect(near(ch_go->transform()->local_position.x, x_before_dm),
               "SpriteRenderer cache: size ignored in draw_mode=0 (offscreen)");
        sr->set_draw_mode(1);  // Sliced: size.x=12 -> world [4, 16] intersects [-5, 5] -> visible!
        anim::update(0.1f, 0.1f, 1.0f);
        expect(ch_go->transform()->local_position.x > x_before_dm + 0.5f,
               "SpriteRenderer cache: draw_mode=1 invalidates cache and uses size");
        const float x_after_dm = ch_go->transform()->local_position.x;
        sr->set_size({1.0f, 1.0f});  // world [9.5, 10.5] -> offscreen again!
        anim::update(0.1f, 0.1f, 1.0f);
        expect(near(ch_go->transform()->local_position.x, x_after_dm),
               "SpriteRenderer cache: size change in draw_mode=1 invalidates cache and culls");

        // has_custom_bounds invalidation (and dynamic update + reset).
        sr->set_draw_mode(0);
        sr->set_custom_bounds({0.0f, 0.0f, 0.0f}, {6.0f, 1.0f, 0.1f});  // world [4, 16] -> visible!
        anim::update(0.1f, 0.1f, 1.0f);
        expect(ch_go->transform()->local_position.x > x_after_dm + 0.5f,
               "SpriteRenderer cache: set_custom_bounds bypasses stale cache and becomes visible");
        const float x_after_cb = ch_go->transform()->local_position.x;
        sr->set_custom_bounds({0.0f, 0.0f, 0.0f}, {0.5f, 0.5f, 0.1f});  // shrink while still custom -> offscreen!
        anim::update(0.1f, 0.1f, 1.0f);
        expect(near(ch_go->transform()->local_position.x, x_after_cb),
               "SpriteRenderer cache: updated custom bounds take effect immediately");
        sr->reset_custom_bounds();
        anim::update(0.1f, 0.1f, 1.0f);
        const anim::CullingCacheStats s_rcb0 = anim::culling_cache_stats();
        anim::update(0.1f, 0.1f, 1.0f);
        const anim::CullingCacheStats s_rcb1 = anim::culling_cache_stats();
        expect(s_rcb1.bounds_recomputes == s_rcb0.bounds_recomputes &&
                   s_rcb1.bounds_cache_hits >= s_rcb0.bounds_cache_hits + 1,
               "SpriteRenderer cache: reset_custom_bounds resumes caching");

        // Sprite retirement invalidates cache (large sprite retired -> point bounds at x=10 -> offscreen!).
        auto* sp_retire = new render::Sprite();
        sp_retire->pixels_per_unit = 100.0f;
        sp_retire->rect = {0, 0, 1200, 200};
        sp_retire->pivot_norm = {0.5f, 0.5f};
        sp_retire->recompute_bounds();
        sr->set_sprite(sp_retire);
        anim::update(0.1f, 0.1f, 1.0f);
        const float x_before_ret = ch_go->transform()->local_position.x;
        expect(x_before_ret > x_after_cb + 0.5f, "SpriteRenderer cache: sp_retire visible before retire");
        retire_object(sp_retire);
        anim::update(0.1f, 0.1f, 1.0f);
        expect(near(ch_go->transform()->local_position.x, x_before_ret),
               "SpriteRenderer cache: Sprite retirement invalidates cache and culls");

        // sprite == nullptr caching (point at transform position).
        sr->set_sprite(nullptr);
        sr_go->transform()->set_local_position({10.0f, 0.0f, 0.0f});  // offscreen point
        anim::update(0.1f, 0.1f, 1.0f);
        const anim::CullingCacheStats sn0 = anim::culling_cache_stats();
        anim::update(0.1f, 0.1f, 1.0f);
        const anim::CullingCacheStats sn1 = anim::culling_cache_stats();
        expect(near(ch_go->transform()->local_position.x, x_before_ret) &&
                   sn1.bounds_recomputes == sn0.bounds_recomputes &&
                   sn1.bounds_cache_hits >= sn0.bounds_cache_hits + 1,
               "SpriteRenderer cache: sprite==nullptr caches offscreen point across frames");
        // Move sprite==nullptr into frustum -> point (0,0,0) IS visible (zero_bounds_uncullable is false for SR).
        sr_go->transform()->set_local_position({0.0f, 0.0f, 0.0f});
        anim::update(0.1f, 0.1f, 1.0f);
        expect(ch_go->transform()->local_position.x > x_before_ret + 0.5f,
               "SpriteRenderer cache: sprite==nullptr point moves into frustum and becomes visible");

        // SpriteRenderer disable / GameObject deactivate culls immediately.
        const float x_before_dis = ch_go->transform()->local_position.x;
        sr->enabled = false;
        anim::update(0.1f, 0.1f, 1.0f);
        expect(near(ch_go->transform()->local_position.x, x_before_dis),
               "SpriteRenderer cache: disabled SpriteRenderer culls");
        sr->enabled = true;
        player::set_active(sr_go, false);
        anim::update(0.1f, 0.1f, 1.0f);
        expect(near(ch_go->transform()->local_position.x, x_before_dis),
               "SpriteRenderer cache: deactivated GameObject culls");
        player::set_active(sr_go, true);

        // CullingCam custom projection & custom world-to-camera matrix caching.
        // Add a second offscreen CullCompletely Animator so per-animator rebuild bugs stand out loudly.
        auto* sr_go2 = make_go("SRTarget2", nullptr);
        sr_go2->transform()->set_local_position({12.0f, 0.0f, 0.0f});
        auto* ch_go2 = make_go("ch", sr_go2->transform());
        auto* sr2 = new render::SpriteRenderer();
        sr2->enabled = true;
        sr2->sprite = sp_small;
        sr_go2->add_component(sr2);
        auto* an2 = new Animator();
        an2->culling_mode = 2;
        an2->controller = ctrl_sr;
        sr_go2->add_component(an2);
        an2->ensure_initialized();

        sr_go->transform()->set_local_position({12.0f, 0.0f, 0.0f});
        sr->set_sprite(sp_small);
        // Custom ortho projection covering X in [-5, 5], Y in [-5, 5]: m[0] = 1/5 = 0.2, m[5] = 0.2.
        auto make_ortho_proj = [](float half_w, float half_h) {
            render::Matrix4 m = render::Matrix4::identity();
            m.at(0, 0) = 1.0f / half_w;
            m.at(1, 1) = 1.0f / half_h;
            m.at(2, 2) = -0.02f;
            return m;
        };
        cam->has_custom_projection = true;
        cam->custom_projection = make_ortho_proj(5.0f, 5.0f);
        anim::reset_culling_cache_stats();
        const float x2_start = ch_go2->transform()->local_position.x;
        anim::update(0.1f, 0.1f, 1.0f);
        const anim::CullingCacheStats cp0 = anim::culling_cache_stats();
        // Run 3 more frames with 2 Animators -> frustum_rebuilds must stay flat (no per-animator or per-frame rebuild!).
        anim::update(0.1f, 0.1f, 1.0f);
        anim::update(0.1f, 0.1f, 1.0f);
        anim::update(0.1f, 0.1f, 1.0f);
        const anim::CullingCacheStats cp1 = anim::culling_cache_stats();
        expect(near(ch_go2->transform()->local_position.x, x2_start) && cp0.frustum_rebuilds == 1 &&
                   cp1.frustum_rebuilds == 1,
               "CullingCam custom projection: frustum rebuilt once across frames and multiple animators");

        // Mutate custom_projection to half_w=20 (sees [-20, 20]) -> rebuilds once and makes x=12 visible!
        cam->custom_projection = make_ortho_proj(20.0f, 5.0f);
        anim::update(0.1f, 0.1f, 1.0f);
        const anim::CullingCacheStats cp2 = anim::culling_cache_stats();
        expect(ch_go2->transform()->local_position.x > x2_start + 0.5f && cp2.frustum_rebuilds == 2,
               "CullingCam custom projection: mutating custom_projection rebuilds once and updates visibility");

        // NaN in custom_projection rebuilds once and fails open safely without thrashing across frames/animators,
        // then restoring a finite matrix rebuilds once and culls again.
        cam->custom_projection = make_ortho_proj(5.0f, 5.0f);
        anim::update(0.1f, 0.1f, 1.0f);
        const float x2_before_nan = ch_go2->transform()->local_position.x;
        const anim::CullingCacheStats cp_nan0 = anim::culling_cache_stats();
        cam->custom_projection.m[0] = std::numeric_limits<float>::quiet_NaN();
        anim::update(0.1f, 0.1f, 1.0f);
        const float x2_nan1 = ch_go2->transform()->local_position.x;
        const anim::CullingCacheStats cp_nan1 = anim::culling_cache_stats();
        anim::update(0.1f, 0.1f, 1.0f);
        anim::update(0.1f, 0.1f, 1.0f);
        const anim::CullingCacheStats cp_nan2 = anim::culling_cache_stats();
        expect(x2_nan1 > x2_before_nan + 0.5f && ch_go2->transform()->local_position.x > x2_nan1 + 0.5f &&
                   cp_nan1.frustum_rebuilds == cp_nan0.frustum_rebuilds + 1 &&
                   cp_nan2.frustum_rebuilds == cp_nan1.frustum_rebuilds,
               "CullingCam custom projection: NaN matrix fails open safely without thrashing frustum rebuilds");
        cam->custom_projection = make_ortho_proj(5.0f, 5.0f);
        anim::update(0.1f, 0.1f, 1.0f);
        const float x2_after_finite = ch_go2->transform()->local_position.x;
        const anim::CullingCacheStats cp_nan3 = anim::culling_cache_stats();
        anim::update(0.1f, 0.1f, 1.0f);
        expect(near(ch_go2->transform()->local_position.x, x2_after_finite) &&
                   cp_nan3.frustum_rebuilds == cp_nan2.frustum_rebuilds + 1,
               "CullingCam custom projection: restoring finite matrix resumes culling");

        // Custom world-to-camera matrix: cached across frames and unaffected by cam->transform() moves.
        cam->has_custom_world_to_camera = true;
        cam->custom_world_to_camera = render::Matrix4::identity();
        cam->custom_world_to_camera.at(2, 2) = -1.0f;  // view centered at x=0, sees [-5, 5]
        anim::reset_culling_cache_stats();
        anim::update(0.1f, 0.1f, 1.0f);
        const anim::CullingCacheStats cw0 = anim::culling_cache_stats();
        cam_go->transform()->set_local_position({12.0f, 0.0f, -10.0f});  // ignored while custom view active
        anim::update(0.1f, 0.1f, 1.0f);
        anim::update(0.1f, 0.1f, 1.0f);
        const anim::CullingCacheStats cw1 = anim::culling_cache_stats();
        expect(near(ch_go2->transform()->local_position.x, x2_after_finite) && cw0.frustum_rebuilds == 1 &&
                   cw1.frustum_rebuilds == 1,
               "CullingCam custom worldToCamera: cached across frames and camera transform moves");

        // Translate custom worldToCamera to look at x=12 (tx = -12) -> rebuilds once and becomes visible!
        cam->custom_world_to_camera.at(0, 3) = -12.0f;
        anim::update(0.1f, 0.1f, 1.0f);
        const anim::CullingCacheStats cw2 = anim::culling_cache_stats();
        expect(ch_go2->transform()->local_position.x > x2_after_finite + 0.5f && cw2.frustum_rebuilds == 2,
               "CullingCam custom worldToCamera: mutating matrix rebuilds once and updates visibility");

        // Turning off has_custom_world_to_camera switches back to cam->transform() (which is at x=12 -> still visible,
        // then moving cam->transform() to x=0 culls it).
        cam->has_custom_world_to_camera = false;
        anim::update(0.1f, 0.1f, 1.0f);
        const anim::CullingCacheStats cw3 = anim::culling_cache_stats();
        cam_go->transform()->set_local_position({0.0f, 0.0f, -10.0f});
        const float x2_before_restore = ch_go2->transform()->local_position.x;
        anim::update(0.1f, 0.1f, 1.0f);
        expect(cw3.frustum_rebuilds == 3 && near(ch_go2->transform()->local_position.x, x2_before_restore),
               "CullingCam custom worldToCamera: disabling custom matrix restores Transform tracking");

        // CullCompletely + AnimatorOverrideController: parameter_plan() still runs while offscreen
        // so removing the last parameter curve via an override releases the parameter to its default.
        {
            const int32_t out_hash = int32_t(h("OutParam"));
            auto cd_param = std::make_shared<anim::ClipData>();
            {
                anim::Binding b;
                b.path = 0;
                b.attribute = uint32_t(out_hash);
                b.type_id = int(ClassID::Animator);
                b.custom_type = 0;
                b.curves = 1;
                b.first_curve = 0;
                cd_param->bindings = {b};
                cd_param->constants = {5.0f};
            }
            auto cd_empty = std::make_shared<anim::ClipData>();
            AnimationClip* clip_param = make_clip("CCParamDrive", 1.0f, true, cd_param);
            AnimationClip* clip_empty = make_clip("CCParamEmpty", 1.0f, true, cd_empty);
            anim::StateMachine sm;
            sm.states = {state("Drive", 0)};
            auto* base_c = make_ctrl({clip_param}, {{uint32_t(out_hash), anim::kParamFloat, 2.0f}},
                                     {sm}, {anim::Layer{}});

            auto* aoc = new RuntimeAnimatorController(ClassID::AnimatorOverrideController);
            aoc->base_controller = base_c;

            GameObject* ov_go = make_go("CCOverrideGO", nullptr);
            ov_go->transform()->set_local_position({0.0f, 0.0f, 0.0f});
            auto* ov_sr = new render::SpriteRenderer();
            ov_sr->enabled = true;
            ov_sr->sprite = sp_small;
            ov_go->add_component(ov_sr);
            auto* ov_a = new Animator();
            ov_a->culling_mode = 2;
            ov_a->controller = aoc;
            ov_go->add_component(ov_a);
            ov_a->ensure_initialized();

            // Onscreen update drives OutParam to 5.0.
            anim::update(0.1f, 0.1f, 1.0f);
            const float driven = anim::get_float(ov_a, out_hash);
            // Move offscreen, remove the curve via override, update while CullCompletely offscreen,
            // then restore the override before querying get_float(). If parameter_plan() ran during
            // the offscreen update, OutParam was released to its authored default (2.0).
            ov_go->transform()->set_local_position({50.0f, 0.0f, 0.0f});
            anim::update(0.1f, 0.1f, 1.0f);
            aoc->overrides.set_override(clip_param, clip_empty);
            anim::update(0.1f, 0.1f, 1.0f);
            aoc->overrides.set_override(clip_param, nullptr);
            const float after_offscreen_release = anim::get_float(ov_a, out_hash);
            expect(near(driven, 5.0f) && near(after_offscreen_release, 2.0f),
                   "CullCompletely offscreen AnimatorOverrideController runs parameter_plan and releases removed curve");

            player::destroy_immediate(ov_go);
            retire_object(aoc);
            retire_object(base_c);
            retire_object(clip_empty);
            retire_object(clip_param);
        }

        player::state.screen_width = prev_sw;
        player::state.screen_height = prev_sh;
        player::destroy_immediate(sr_go2);
        player::destroy_immediate(other_quiet_go);
        player::destroy_immediate(unrelated_go);
        player::destroy_immediate(parent_go);
        player::destroy_immediate(cam_go);
        retire_object(ctrl_sr);
        retire_object(clip);
        retire_object(sp_other);
        retire_object(sp_pivot);
        retire_object(sp_big);
        retire_object(sp_small);
        flush_graveyard();
    }

    // anim::MemoryStats breakdown disjointness: compiled_plan and bind_cache_ref must not be
    // double- or triple-counted inside runtimes / bind_caches / timelines.
    {
        auto cd = std::make_shared<anim::ClipData>();
        {
            anim::Binding b;
            b.path = h("child");
            b.attribute = 1;  // localPosition.x
            b.type_id = int(ClassID::Transform);
            b.custom_type = 0;
            b.curves = 1;
            b.first_curve = 0;
            cd->bindings = {b};
            cd->constants = {3.0f};
        }
        AnimationClip* clip = make_clip("MemStatsClip", 1.0f, true, cd);
        anim::StateMachine sm;
        sm.states = {state("Idle", 0)};
        RuntimeAnimatorController* ctrl = make_ctrl({clip}, {}, {sm}, {anim::Layer{}});

        GameObject* root_go = make_go("MemStatsRoot", nullptr);
        GameObject* child_go = make_go("child", root_go->transform());
        (void)child_go;
        auto* a = new Animator();
        a->controller = ctrl;
        root_go->add_component(a);
        a->ensure_initialized();
        anim::update(0.05f, 0.05f, 1.0f);

        auto verify_disjoint = [&](const char* label) {
            std::unordered_set<const void*> seen;
            HeapBytes anim_bytes;
            anim::MemoryStats anim_bd;
            anim::add_animator_memory(a, seen, anim_bytes, &anim_bd);
            const HeapBytes beh = vector_heap_bytes(a->behaviour_instances);
            const size_t bd_cost = anim_bd.runtimes.cost + anim_bd.bind_caches.cost + anim_bd.timelines.cost +
                                   anim_bd.controller_plans.cost;
            const size_t bd_req = anim_bd.runtimes.requested + anim_bd.bind_caches.requested +
                                  anim_bd.timelines.requested + anim_bd.controller_plans.requested;
            const size_t bd_blks = anim_bd.runtimes.blocks + anim_bd.bind_caches.blocks + anim_bd.timelines.blocks +
                                   anim_bd.controller_plans.blocks;
            expect(anim_bd.runtime_count == 1 && anim_bd.bind_cache_count == 1 && anim_bd.controller_plan_count == 1,
                   label);
            expect(anim_bd.runtimes.cost > 0 && anim_bd.bind_caches.cost > 0 && anim_bd.controller_plans.cost > 0,
                   label);
            expect(anim_bytes.cost == beh.cost + bd_cost && anim_bytes.requested == beh.requested + bd_req &&
                       anim_bytes.blocks == beh.blocks + bd_blks,
                   label);
        };

        expect(a->runtime != nullptr && a->bind_cache != nullptr && a->runtime->compiled_plan != nullptr,
               "anim::MemoryStats test setup populates runtime, bind_cache, and compiled_plan");
        verify_disjoint("anim::MemoryStats breakdown is exactly disjoint (initial runtime + bind_cache + compiled_plan)");

        // Trigger deactivation (releases runtime while retaining bind_cache) and test bind_cache-only disjointness,
        // then reactivate to hit the bind_cache fast path so runtime->bind_cache_ref is also populated.
        player::set_active(root_go, false);
        anim::update(0.05f, 0.05f, 1.0f);
        expect(a->runtime == nullptr && a->bind_cache != nullptr && a->bind_cache->plan != nullptr,
               "anim::MemoryStats test deactivation retains bind_cache with plan");
        {
            std::unordered_set<const void*> seen;
            HeapBytes bc_only_bytes;
            anim::MemoryStats bc_only_bd;
            anim::add_animator_memory(a, seen, bc_only_bytes, &bc_only_bd);
            expect(bc_only_bd.runtime_count == 0 && bc_only_bd.bind_cache_count == 1 &&
                       bc_only_bd.controller_plan_count == 1 && bc_only_bd.bind_caches.cost > 0 &&
                       bc_only_bd.controller_plans.cost > 0 &&
                       bc_only_bytes.cost == bc_only_bd.bind_caches.cost + bc_only_bd.controller_plans.cost,
                   "anim::MemoryStats breakdown is exactly disjoint (bind_cache-only + compiled_plan)");
        }
        player::set_active(root_go, true);
        a->ensure_initialized();
        anim::update(0.05f, 0.05f, 1.0f);
        expect(a->runtime != nullptr && a->runtime->bind_cache_ref != nullptr &&
                   a->runtime->compiled_plan != nullptr,
               "anim::MemoryStats test reactivation populates runtime->bind_cache_ref");
        verify_disjoint("anim::MemoryStats breakdown is exactly disjoint (with runtime->bind_cache_ref hit)");

        // Verify behaviour_instances + shared controller plan deduplication across Animator and Controller.
        a->behaviour_instances.reserve(4);
        a->behaviour_instances.push_back({1, 2});
        verify_disjoint("anim::MemoryStats breakdown accounts cleanly for behaviour_instances");
        {
            std::unordered_set<const void*> seen;
            HeapBytes total;
            anim::MemoryStats bd;
            anim::add_animator_memory(a, seen, total, &bd);
            anim::add_controller_plan_memory(ctrl, seen, total, &bd);
            const size_t beh_cost = vector_heap_bytes(a->behaviour_instances).cost;
            const size_t bd_cost = bd.runtimes.cost + bd.bind_caches.cost + bd.timelines.cost + bd.controller_plans.cost;
            expect(bd.controller_plan_count == 1 && total.cost == beh_cost + bd_cost,
                   "anim::MemoryStats deduplicates shared compiled_plan across Animator and Controller");
        }

        // Verify TimelineRuntime with unseen compiled_plan + bind_cache_ref does not double-count into timelines.
        {
            auto* ta = new Animator();
            ta->timeline = std::make_unique<anim::TimelineRuntime>();
            ta->timeline->rt.compiled_plan = a->runtime->compiled_plan;
            ta->timeline->rt.bind_cache_ref = a->bind_cache;
            std::unordered_set<const void*> seen;
            HeapBytes tl_bytes;
            anim::MemoryStats tl_bd;
            anim::add_animator_memory(ta, seen, tl_bytes, &tl_bd);
            const size_t tl_bd_cost = tl_bd.runtimes.cost + tl_bd.bind_caches.cost + tl_bd.timelines.cost +
                                      tl_bd.controller_plans.cost;
            expect(tl_bd.timeline_count == 1 && tl_bd.bind_cache_count == 1 && tl_bd.controller_plan_count == 1 &&
                       tl_bd.timelines.cost > 0 && tl_bd.bind_caches.cost > 0 && tl_bd.controller_plans.cost > 0 &&
                       tl_bytes.cost == tl_bd_cost,
                   "anim::MemoryStats timeline breakdown is exactly disjoint from bind_caches and controller_plans");
            delete ta;
        }

        player::destroy_immediate(root_go);
        retire_object(ctrl);
        retire_object(clip);
        flush_graveyard();
    }

    if (g_failures) std::printf("%d failure(s)\n", g_failures);
    return g_failures ? 1 : 0;
}

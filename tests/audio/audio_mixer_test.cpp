// AudioMixer (audio/audio_mixer.h, bindings/audio_mixer.cpp): a source routed to a group plays at the group chain's
// volume; snapshots and their transitions, SetFloat / GetFloat / ClearFloat on exposed parameters, group pitch and
// mute, a mixer played into another's group, and Play On Awake. Null frame-driven output; the mix is read directly.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "test_env.h"
#include "assets/asset_objects.h"
#include "audio/audio.h"
#include "audio/audio_mixer.h"
#include "audio/clip.h"
#include "audio/decoder.h"
#include "audio/mixer.h"
#include "player/player.h"
#include "core/object.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

using namespace radical;

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

template <class F>
F icall(const char* name) {
    return reinterpret_cast<F>(icalls::registered_for_test(name));
}

uint32_t hash(const char* s) { return audio::crc32(reinterpret_cast<const uint8_t*>(s), std::strlen(s)); }

struct Span {
    std::u16string text;
    managed::ManagedSpanWrapper w;
    explicit Span(const char* s) : text(managed::utf8_to_utf16(s)), w{text.data(), int32_t(text.size())} {}
};

float db(float gain) { return 20.0f * std::log10(gain); }

// Minimal managed runtime for the direct bindings. Let the real wrapper cache and array write barrier
// populate the result, including m_CachedPtr (offset zero without managed::init).
void test_direct_bindings(audio::AudioMixer* mx, audio::AudioMixerGroup* music, audio::AudioSourceComponent* src) {
    using Find = Il2CppArray* (*)(Il2CppObject*, Il2CppString*);
    using Getter = Il2CppObject* (*)(Il2CppObject*);
    auto find = icall<Find>("UnityEngine.Audio.AudioMixer::FindMatchingGroups(System.String)");
    auto owner = icall<Getter>("UnityEngine.Audio.AudioMixerGroup::get_audioMixer()");
    auto get_group = icall<Getter>("UnityEngine.AudioSource::get_outputAudioMixerGroup()");
    auto set_group = icall<void (*)(Il2CppObject*, Il2CppObject*)>(
        "UnityEngine.AudioSource::set_outputAudioMixerGroup(UnityEngine.Audio.AudioMixerGroup)");
    auto set = icall<bool (*)(Il2CppObject*, Il2CppString*, float)>(
        "UnityEngine.Audio.AudioMixer::SetFloat(System.String,System.Single)");
    auto get = icall<bool (*)(Il2CppObject*, Il2CppString*, float*)>(
        "UnityEngine.Audio.AudioMixer::GetFloat(System.String,System.Single&)");
    auto clear = icall<bool (*)(Il2CppObject*, Il2CppString*)>("UnityEngine.Audio.AudioMixer::ClearFloat(System.String)");
    if (!find || !owner || !get_group || !set_group || !set || !get || !clear) {
        expect(false, "the direct audio mixer bindings are registered");
        return;
    }

    static int group_type, mixer_type;
    il2cpp::il2cpp_domain_get = []() -> Il2CppDomain* { return nullptr; };
    il2cpp::il2cpp_domain_get_assemblies = [](const Il2CppDomain*, size_t* n) {
        static const Il2CppAssembly* assembly = nullptr;
        *n = 1;
        return &assembly;
    };
    il2cpp::il2cpp_assembly_get_image = [](const Il2CppAssembly*) -> const Il2CppImage* { return nullptr; };
    il2cpp::il2cpp_image_get_name = [](const Il2CppImage*) { return "UnityEngine.AudioModule.dll"; };
    il2cpp::il2cpp_class_from_name = [](const Il2CppImage*, const char* ns, const char* name) -> Il2CppClass* {
        if (std::strcmp(ns, "UnityEngine.Audio") || std::strcmp(name, "AudioMixerGroup")) return nullptr;
        return reinterpret_cast<Il2CppClass*>(&group_type);
    };
    il2cpp::il2cpp_string_length = [](Il2CppString* s) { return reinterpret_cast<Span*>(s)->w.length; };
    il2cpp::il2cpp_string_chars = [](Il2CppString* s) {
        return static_cast<Il2CppChar*>(reinterpret_cast<Span*>(s)->w.begin);
    };
    il2cpp::il2cpp_gc_alloc_fixed = [](size_t n) { return std::calloc(1, n); };
    il2cpp::il2cpp_gc_wbarrier_set_field = [](Il2CppObject*, void** slot, void* value) { *slot = value; };
    il2cpp::il2cpp_object_new = [](const Il2CppClass*) { return reinterpret_cast<Il2CppObject*>(new intptr_t{}); };
    using Array = std::vector<Il2CppObject*>;
    il2cpp::il2cpp_array_new = [](Il2CppClass* element, uintptr_t n) {
        expect(element == reinterpret_cast<Il2CppClass*>(&group_type), "the result is an AudioMixerGroup array");
        return reinterpret_cast<Il2CppArray*>(new Array(n));
    };
    il2cpp::il2cpp_array_data_ptr = [](Il2CppArray* a) -> void* { return reinterpret_cast<Array*>(a)->data(); };

    music->managed_class = reinterpret_cast<Il2CppClass*>(&group_type);
    mx->managed_class = reinterpret_cast<Il2CppClass*>(&mixer_type);
    Il2CppObject* mixer = managed::wrapper_of(mx);
    intptr_t source_ptr = reinterpret_cast<intptr_t>(src);
    auto* source = reinterpret_cast<Il2CppObject*>(&source_ptr);
    Span path("Master/Music"), missing("missing"), param("musicVol");
    auto* name = reinterpret_cast<Il2CppString*>(&param);
    auto* unknown = reinterpret_cast<Il2CppString*>(&missing);
    auto* match = reinterpret_cast<Array*>(find(mixer, reinterpret_cast<Il2CppString*>(&path)));
    auto* empty = reinterpret_cast<Array*>(find(mixer, unknown));
    expect(empty && empty->empty(), "a missing path returns an empty array");
    expect(match && match->size() == 1 && managed::cached_ptr(match->front()) == reinterpret_cast<intptr_t>(music),
           "a matching path returns the live group wrapper");
    if (match && match->size() == 1) {
        auto* group = match->front();
        expect(owner(group) == mixer, "the group returns its original managed mixer");
        set_group(source, group);
        expect(get_group(source) == group && src->source.bus_id > 0, "setting a managed group routes the source");
        set_group(source, nullptr);
        expect(!get_group(source) && !src->source.bus_id, "a null group restores the listener route");
    }
    float v = 0;
    expect(set(mixer, name, -12) && get(mixer, name, &v) && v == -12 && mx->value(2) == -12,
           "direct SetFloat and GetFloat share the mixer's exposed parameter");
    expect(clear(mixer, name) && get(mixer, name, &v) && v == 0, "direct ClearFloat restores the snapshot");
    expect(!set(mixer, unknown, 1) && !get(mixer, unknown, &v) && !clear(mixer, unknown),
           "direct parameter calls reject unknown names");
}

}  // namespace

int main() {
    radical::test::set_env("RADICAL_AUDIO", "null");
    radical::test::set_env("RADICAL_AUDIO_CLOCK", "frames");
    using PlayHelper = void (*)(intptr_t, uint64_t);
    using SetB = void (*)(intptr_t, bool);
    using SetGroup = void (*)(intptr_t, intptr_t);
    using Transition = void (*)(intptr_t, intptr_t, float);
    using SetFloat = bool (*)(intptr_t, managed::ManagedSpanWrapper*, float);
    using GetFloat = bool (*)(intptr_t, managed::ManagedSpanWrapper*, float*);
    using ClearFloat = bool (*)(intptr_t, managed::ManagedSpanWrapper*);
    using Audibility = float (*)(intptr_t, intptr_t);
    using GetI = int32_t (*)(intptr_t);
    auto play = icall<PlayHelper>("UnityEngine.AudioSource::PlayHelper_Injected(System.IntPtr,System.UInt64)");
    auto set_loop = icall<SetB>("UnityEngine.AudioSource::set_loop_Injected(System.IntPtr,System.Boolean)");
    auto stop = icall<SetB>("UnityEngine.AudioSource::Stop_Injected(System.IntPtr,System.Boolean)");
    auto set_group = icall<SetGroup>(
        "UnityEngine.AudioSource::set_outputAudioMixerGroup_Injected(System.IntPtr,System.IntPtr)");
    auto transition = icall<Transition>(
        "UnityEngine.Audio.AudioMixer::TransitionToSnapshotInternal_Injected(System.IntPtr,System.IntPtr,System.Single)");
    auto set_float = icall<SetFloat>(
        "UnityEngine.Audio.AudioMixer::SetFloat_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,"
        "System.Single)");
    auto get_float = icall<GetFloat>(
        "UnityEngine.Audio.AudioMixer::GetFloat_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,"
        "System.Single&)");
    auto clear_float = icall<ClearFloat>(
        "UnityEngine.Audio.AudioMixer::ClearFloat_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)");
    auto audibility = icall<Audibility>(
        "UnityEngine.Audio.AudioMixer::GetAbsoluteAudibilityFromGroup_Injected(System.IntPtr,System.IntPtr)");
    auto get_samples = icall<GetI>("UnityEngine.AudioSource::get_timeSamples_Injected(System.IntPtr)");
    auto set_output = icall<SetGroup>(
        "UnityEngine.Audio.AudioMixer::set_outputAudioMixerGroup_Injected(System.IntPtr,System.IntPtr)");
    if (!play || !set_loop || !stop || !set_group || !transition || !set_float || !get_float || !clear_float ||
        !audibility || !get_samples || !set_output) {
        expect(false, "the AudioMixer icalls are registered");
        return 1;
    }
    audio::Mixer* m = audio::mixer();
    if (!m) {
        expect(false, "the null mixer starts");
        return 1;
    }
    const int rate = m->rate();
    const int block = m->config().block;

    // A mixer as a build stores it: Master (volume p0, pitch p1) > Music (p2, p3); SFX (p4, p5) under Master.
    // Snapshot "Default": everything at 0 dB, pitch 1; "Quiet": Music at -20 dB, Master pitch 2. Music's volume is
    // exposed as "musicVol".
    auto* mx = new audio::AudioMixer();
    mx->name = "Test";
    mx->groups.resize(3);
    const char* names[3] = {"Master", "Music", "SFX"};
    for (int i = 0; i < 3; i++) {
        mx->groups[i].name = names[i];
        mx->groups[i].guid.d[0] = uint32_t(100 + i);
        mx->groups[i].parent = i == 0 ? -1 : 0;
        mx->groups[i].volume = uint32_t(2 * i);
        mx->groups[i].pitch = uint32_t(2 * i + 1);
    }
    mx->snapshots.resize(2);
    mx->snapshots[0].name = "Default";
    mx->snapshots[0].values = {0, 1, 0, 1, 0, 1};
    mx->snapshots[1].name = "Quiet";
    mx->snapshots[1].values = {0, 2, -20, 1, 0, 1};
    for (int i = 0; i < 2; i++) {
        mx->snapshots[i].guid.d[0] = uint32_t(200 + i);
        mx->snapshots[i].curves.assign(6, 0);
    }
    mx->exposed.push_back({hash("musicVol"), 2});
    mx->init(0);
    audio::AudioMixerGroup* groups[3];
    for (int i = 0; i < 3; i++) {
        groups[i] = new audio::AudioMixerGroup();
        groups[i]->mixer_id = mx->instance_id;
        groups[i]->guid = mx->groups[i].guid;
        mx->groups[i].object_id = groups[i]->instance_id;
    }
    audio::AudioMixerSnapshot* snaps[2];
    for (int i = 0; i < 2; i++) {
        snaps[i] = new audio::AudioMixerSnapshot();
        snaps[i]->mixer_id = mx->instance_id;
        snaps[i]->guid = mx->snapshots[i].guid;
        mx->snapshots[i].object_id = snaps[i]->instance_id;
    }
    const auto mself = reinterpret_cast<intptr_t>(mx);
    expect(groups[1]->index() == 1 && snaps[1]->index() == 1 && groups[1]->mixer() == mx,
           "groups and snapshots find their mixer and their index by GUID");

    // A looping DC source at +0.5 full scale, at the mixer's rate.
    auto* src = new audio::AudioSourceComponent();
    const auto self = reinterpret_cast<intptr_t>(src);
    src->clip_resolved = true;
    m->set_clip(src->source, audio::ClipAudio::from_pcm16("dc", std::vector<int16_t>(size_t(rate), 16384), 1, rate));
    set_loop(self, true);
    set_group(self, reinterpret_cast<intptr_t>(groups[1]));
    play(self, 0);
    std::vector<float> buf(size_t(block) * 2, 0.0f);
    auto level = [&]() {
        m->render(buf.data(), block);
        return buf[size_t(block - 1) * 2];
    };
    expect(std::fabs(level() - 0.5f) < 0.002f, "a source in a 0 dB group plays at its own level");
    expect(src->source.bus_id > 0, "the source plays through its group's bus");

    Span music("musicVol"), nope("nope");
    float v = 1;
    expect(get_float(mself, &music.w, &v) && v == 0.0f, "GetFloat reads the exposed parameter (0 dB)");
    expect(!get_float(mself, &nope.w, &v) && !set_float(mself, &nope.w, 1.0f),
           "GetFloat / SetFloat of a name that isn't exposed fail");
    expect(set_float(mself, &music.w, -6.0206f), "SetFloat on an exposed parameter");
    const float half = level();
    expect(std::fabs(half - 0.25f) < 0.002f, "SetFloat -6 dB halves the group's level");
    expect(std::fabs(audibility(mself, reinterpret_cast<intptr_t>(groups[1])) - 0.5f) < 0.001f,
           "GetAbsoluteAudibilityFromGroup is the chain's gain");

    // A snapshot transition doesn't move an overridden parameter; ClearFloat hands it back to the snapshots.
    transition(mself, reinterpret_cast<intptr_t>(snaps[1]), 1.0f);
    audio::update_frame(0.5f, 0.5f);
    expect(std::fabs(level() - 0.25f) < 0.002f, "SetFloat overrides the snapshot's value");
    expect(clear_float(mself, &music.w), "ClearFloat");
    const float mid = level();
    expect(std::fabs(db(mid / 0.5f) - (-10.0f)) < 0.1f, "halfway through a 1 s transition to -20 dB the group is at -10 dB");
    audio::update_frame(0.6f, 0.6f);
    const float end = level();
    expect(std::fabs(db(end / 0.5f) - (-20.0f)) < 0.1f, "the transition ends at the snapshot's -20 dB");
    expect(get_float(mself, &music.w, &v) && std::fabs(v + 20.0f) < 1e-4f, "GetFloat follows the snapshot");

    // Pitch: the "Quiet" snapshot set Master's pitch to 2, so the source plays its clip twice as fast.
    const int32_t before = get_samples(self);
    for (int i = 0; i < 4; i++) level();
    const int32_t moved = (get_samples(self) - before + rate) % rate;
    expect(std::abs(moved - 8 * block) <= 2, "a group's pitch multiplies its sources' pitch (2x: twice the frames)");
    // Above 3x: the source's own pitch 2 (its 0..3 limit) times the group's 2 is 4, not clamped to 3.
    using SetPitch = void (*)(intptr_t, float);
    auto set_pitch = icall<SetPitch>("UnityEngine.AudioSource::SetPitch_Injected(System.IntPtr,System.Single)");
    set_pitch(self, 2.0f);
    const int32_t before4 = get_samples(self);
    for (int i = 0; i < 2; i++) level();
    const int32_t moved4 = (get_samples(self) - before4 + rate) % rate;
    expect(std::abs(moved4 - 8 * block) <= 2, "source pitch 2 x group pitch 2 plays at 4x, past the source's 3x limit");
    set_pitch(self, 1.0f);
    transition(mself, reinterpret_cast<intptr_t>(snaps[0]), 0.0f);
    expect(std::fabs(level() - 0.5f) < 0.002f, "a 0 s transition back to Default is immediate");

    // Mute (a group's, from the data): silent, its parents untouched.
    mx->groups[1].mute = true;
    transition(mself, reinterpret_cast<intptr_t>(snaps[0]), 0.0f);
    expect(std::fabs(level()) < 1e-6f, "a muted group is silent");
    mx->groups[1].mute = false;
    transition(mself, reinterpret_cast<intptr_t>(snaps[0]), 0.0f);

    // A second mixer playing into the first's SFX group, its own group at -6 dB: -6 dB in all (SFX is 0 dB).
    auto* mx2 = new audio::AudioMixer();
    mx2->groups.resize(1);
    mx2->groups[0].name = "Master";
    mx2->groups[0].guid.d[0] = 300;
    mx2->groups[0].volume = 0;
    mx2->groups[0].pitch = 1;
    mx2->snapshots.resize(1);
    mx2->snapshots[0].values = {-6.0206f, 1};
    mx2->snapshots[0].curves.assign(2, 0);
    mx2->init(0);
    auto* g2 = new audio::AudioMixerGroup();
    g2->mixer_id = mx2->instance_id;
    g2->guid = mx2->groups[0].guid;
    mx2->groups[0].object_id = g2->instance_id;
    set_output(reinterpret_cast<intptr_t>(mx2), reinterpret_cast<intptr_t>(groups[2]));
    set_group(self, reinterpret_cast<intptr_t>(g2));
    expect(std::fabs(level() - 0.25f) < 0.002f, "a mixer plays through the group its output names");
    mx->transition({{1, 1.0f}}, 0.0f);  // Quiet: SFX untouched, Master pitch 2
    expect(std::fabs(level() - 0.25f) < 0.002f, "the other mixer's Music volume doesn't reach SFX");
    mx->transition({{0, 1.0f}}, 0.0f);
    set_group(self, 0);
    expect(std::fabs(level() - 0.5f) < 0.002f && src->source.bus_id == 0,
           "outputAudioMixerGroup = null plays straight to the listener again");
    stop(self, true);

    // Play On Awake, through the player's own activation paths: a source with a clip plays when it wakes (its
    // GameObject, or a parent, activated; or the source enabled), unless a script played or stopped it that frame; a
    // source with playOnAwake off doesn't; and nothing is looked at in a frame where no source woke.
    auto make_go = [](GameObject* parent) {
        auto* go = new GameObject();
        auto* t = new Transform();
        go->add_component(t);
        go->set_active_self(false);
        if (parent) t->set_parent(parent->transform(), false);
        return go;
    };
    auto* clip = new AudioClip();
    clip->name = "awake";
    auto add_source = [&](GameObject* go, bool awake) {
        auto* s = new audio::AudioSourceComponent();
        go->add_component(s);
        s->clip = clip;
        s->clip_resolved = true;
        s->play_on_awake = awake;
        m->set_clip(s->source, audio::ClipAudio::from_pcm16("awake", std::vector<int16_t>(size_t(rate), 8192), 1, rate));
        return s;
    };
    GameObject* go_a = make_go(nullptr);
    GameObject* go_b = make_go(nullptr);
    GameObject* go_c = make_go(nullptr);
    GameObject* parent = make_go(nullptr);
    GameObject* child = make_go(parent);
    child->set_active_self(true);  // active itself, inactive in the hierarchy until its parent is
    audio::AudioSourceComponent* a = add_source(go_a, true);
    audio::AudioSourceComponent* b = add_source(go_b, false);
    audio::AudioSourceComponent* c = add_source(go_c, true);
    audio::AudioSourceComponent* d = add_source(child, true);
    audio::update_frame(0.016f, 0.016f);
    expect(!m->is_playing(a->source) && !m->is_playing(d->source), "an inactive source doesn't play on awake");
    player::set_active(go_a, true);
    player::set_active(go_b, true);
    player::set_active(go_c, true);
    player::set_active(parent, true);
    stop(reinterpret_cast<intptr_t>(c), true);  // a script stops it in the frame it woke
    expect(a->awake_queued && d->awake_queued && !b->awake_queued, "activation queues only playOnAwake sources");
    audio::update_frame(0.016f, 0.016f);
    expect(m->is_playing(a->source), "a source with playOnAwake plays when its GameObject becomes active");
    expect(m->is_playing(d->source), "activating a parent wakes an enabled child source");
    expect(!m->is_playing(b->source), "playOnAwake off: no play");
    expect(!m->is_playing(c->source), "a source stopped by a script in its waking frame stays stopped");
    stop(reinterpret_cast<intptr_t>(a), true);
    audio::update_frame(0.016f, 0.016f);
    expect(!m->is_playing(a->source) && !a->awake_queued, "an active source plays on awake once, not every frame");
    player::set_behaviour_enabled(a, false);
    player::set_behaviour_enabled(a, true);
    expect(a->awake_queued, "enabling an active source queues it");
    audio::update_frame(0.016f, 0.016f);
    expect(m->is_playing(a->source), "an enabled source plays on awake");

    test_direct_bindings(mx, groups[1], src);

    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    std::fflush(stdout);
    std::_Exit(g_failures ? 1 : 0);
}

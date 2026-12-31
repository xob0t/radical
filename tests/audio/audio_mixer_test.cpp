// AudioMixer (audio/audio_mixer.h, bindings/audio_mixer.cpp): a source routed to a group plays at the group chain's
// volume; snapshots and their transitions, SetFloat / GetFloat / ClearFloat on exposed parameters, group pitch and
// mute, a mixer played into another's group, and Play On Awake. Null frame-driven output; the mix is read directly.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <thread>
#include <vector>

#include "test_env.h"
#include "assets/asset_objects.h"
#include "assets/assets.h"
#include "serialize/asset_db.h"
#include "audio/audio.h"
#include "audio/audio_mixer.h"
#include "audio/clip.h"
#include "audio/decoder.h"
#include "audio/mixer.h"
#include "player/player.h"
#include "core/object.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"
#include "test_runner.h"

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
    auto transition_snaps = icall<void (*)(Il2CppObject*, Il2CppArray*, Il2CppArray*, float)>(
        "UnityEngine.Audio.AudioMixer::TransitionToSnapshots(UnityEngine.Audio.AudioMixerSnapshot[],System.Single[],System.Single)");
    if (!find || !owner || !get_group || !set_group || !set || !get || !clear || !transition_snaps) {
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
    auto set_filters = icall<void (*)(Il2CppObject*, float, float, float, float)>(
        "Radical.Audio::SetSourceFilters(UnityEngine.AudioSource,System.Single,System.Single,System.Single,System.Single)");
    expect(set_filters != nullptr, "per-source filter binding registered");
    if (set_filters) {
        set_filters(source, 900, 2, 250, 1);
        audio::route_source(src);
        const auto& filters = src->source.filters;
        expect(filters.low_hz == 900 && filters.low_q == 2 && filters.high_hz == 250 && filters.high_q == 1,
               "per-source filters survive first play routing");
        set_filters(source, 0, 1, 0, 1);
        expect(filters.low_hz == 0 && filters.high_hz == 0, "a pooled source clears both filters");
    }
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

    // Unity 2020 TransitionToSnapshots(AudioMixerSnapshot[], float[], float) blends snapshot weights directly.
    if (mx->snapshots.size() >= 2) {
        auto* s0 = fast_object_cast<audio::AudioMixerSnapshot>(find_object(mx->snapshots[0].object_id));
        auto* s1 = fast_object_cast<audio::AudioMixerSnapshot>(find_object(mx->snapshots[1].object_id));
        if (s0 && s1) {
            static int snap_type;
            s0->managed_class = reinterpret_cast<Il2CppClass*>(&snap_type);
            s1->managed_class = reinterpret_cast<Il2CppClass*>(&snap_type);
            struct MockArray {
                uint32_t len;
                void* data;
            };
            Il2CppObject* snap_elems[2] = {managed::wrapper_of(s0), managed::wrapper_of(s1)};
            float weight_elems[2] = {0.25f, 0.75f};
            MockArray snap_arr{2, snap_elems};
            MockArray weight_arr{2, weight_elems};
            auto prev_len = il2cpp::il2cpp_array_length;
            auto prev_data = il2cpp::il2cpp_array_data_ptr;
            il2cpp::il2cpp_array_length = [](Il2CppArray* a) { return reinterpret_cast<MockArray*>(a)->len; };
            il2cpp::il2cpp_array_data_ptr = [](Il2CppArray* a) { return reinterpret_cast<MockArray*>(a)->data; };
            transition_snaps(mixer, reinterpret_cast<Il2CppArray*>(&snap_arr),
                             reinterpret_cast<Il2CppArray*>(&weight_arr), 0.0f);
            il2cpp::il2cpp_array_length = prev_len;
            il2cpp::il2cpp_array_data_ptr = prev_data;
            const float expected = 0.25f * mx->snapshots[0].values[2] + 0.75f * mx->snapshots[1].values[2];
            expect(std::fabs(mx->value(2) - expected) < 1e-4f,
                   "direct TransitionToSnapshots blends snapshot weights into mixer parameters");
        }
    }
}

// ReverbProbe.cs builds the same graph in Unity 2020. Optionally use its actual serialized mixer
// so the checks below also cover the release TypeTree, parameter order, flags and group references.
audio::AudioMixer* load_room(const char* data, const char* schemas) {
    if (!assets::open(data, schemas)) return nullptr;
    auto* file = assets::db().file("sharedassets0.assets");
    if (file)
        for (const auto& info : file->objects()) {
            serialize::ObjectHandle h{file, &info};
            if (h.class_id() == int(ClassID::AudioMixer)) return fast_object_cast<audio::AudioMixer>(assets::load(h));
        }
    return nullptr;
}

void test_reverb(audio::Mixer& m, audio::AudioMixer& room) {
    const int block = m.config().block, rate = m.rate();
    const int frames = ((2 * rate + block - 1) / block) * block;
    const int at = 4096;
    std::vector<int16_t> pcm(size_t(at + 512) * 2);
    pcm[at * 2] = pcm[at * 2 + 1] = 4096;
    audio::Source s;
    m.set_clip(s, audio::ClipAudio::from_pcm16("impulse", pcm, 2, rate));
    std::vector<float> out(size_t(frames) * 2);
    auto impulse = [&](int group, bool automate = false) {
        room.update(0);
        m.set_source_bus(s, room.bus_for(group));
        m.play(s);
        if (automate) {
            const int split = ((at + rate / 6) / block) * block;
            m.render(out.data(), split);
            room.set_float("Reverb", -600);
            room.set_float("Reverb Delay", 0.1f);
            room.update(0);
            m.flush_staged();
            m.render(out.data() + 2 * split, frames - split);
        } else {
            m.render(out.data(), frames);
        }
        m.collect();
        return out[at * 2] * 8.0f;
    };
    auto energy = [&](int start_ms, int end_ms) {
        double sum = 0;
        for (int i = 2 * (at + start_ms * rate / 1000); i < 2 * (at + end_ms * rate / 1000); i++)
            sum += double(out[i]) * out[i];
        return 10.0 * std::log10(sum * 32.0 + 1e-20);  // average channels, relative to .125 squared
    };
    expect(std::fabs(impulse(1) - 0.501187f) < 1e-5f, "SFX Reverb snapshot dry -600 mB");
    if (room.groups.size() > 4)
        expect(std::fabs(impulse(4) - 0.501187f) < 1e-5f, "child voices pass through the parent reverb once");
    expect(std::fabs(impulse(2) - 1) < 1e-6f, "effect bypass on sibling");
    expect(std::fabs(impulse(3) - 1) < 1e-6f, "group bypass on sibling");
    for (float dry : {0.f, -1200.f, -8000.f, -10000.f}) {
        expect(room.set_float("Dry Level", dry) &&
                   std::fabs(impulse(1) / std::pow(10.f, dry / 2000.f) - 1) < 1e-4f,
               "dry millibel override including the nonzero -10000 mB floor");
    }
    expect(room.clear_float("Dry Level") && std::fabs(impulse(1) - 0.501187f) < 1e-5f, "restore snapshot dry");
    room.set_float("Dry Level", -10000);
    room.set_float("Room", 0);
    room.set_float("Decay HF Ratio", 1);
    impulse(1);
    const double late = energy(1, 1000);
    expect(energy(1, 35) < -75 && std::fabs(late - 3) < 1 && std::fabs(energy(500, 1000) + 25.1) < 5,
           "late-only energy and decay against Unity 2020 stereo AudioRenderer");
    room.set_float("Room", -600);
    impulse(1);
    expect(std::fabs(energy(1, 1000) - late + 6) < 0.1, "Room attenuates the wet signal");
    room.set_float("Room", 0);
    impulse(1, true);
    expect(std::fabs(energy(250, 500) + 16.9) < 5, "a live reverb level and delay edit keeps the decaying tail");
    room.set_float("Reverb Delay", .04f);
    room.set_float("Reverb", 0);
    impulse(1);
    expect(std::fabs(energy(1, 1000) - late) < 0.1, "restoring Reverb preserves the late level");
    room.set_float("Room HF", -3000);
    impulse(1);
    expect(std::fabs(energy(1, 1000) + 12.4) < 3, "Room HF damps the wet response");
    room.set_float("Room HF", 0);
    room.set_float("Decay Time", .35f);
    impulse(1);
    expect(std::fabs(energy(1, 1000) - 3) < 1 && energy(500, 1000) < -60, "short decay retains initial energy");
    room.set_float("Reverb", -10000);
    room.set_float("Reflections", 0);
    impulse(1);
    expect(energy(1, 19) < -75 && std::fabs(energy(19, 50) + .3) < 1 && std::fabs(energy(1, 1000) - 3) < 1 &&
               energy(250, 1000) < -70,
           "isolated early reflections at 20 ms");
}

void test_room(audio::Mixer& m, int argc, char** argv) {
    if (argc == 3) {
        auto* room = load_room(argv[1], argv[2]);
        expect(room && room->groups.size() == 4, "loaded the Unity reverb fixture");
        if (room && room->groups.size() == 4) test_reverb(m, *room);
        return;
    }
    audio::AudioMixer room;
    room.groups.resize(5);
    room.groups[4].parent = 1;
    room.groups[3].bypass_effects = true;
    room.snapshots.resize(2);
    room.snapshots[0].values = {-600, -10000, 0, 1, .5f, -10000, .02f, 0, .04f, 100, 100, 5000, 0, 250};
    room.snapshots[1].values = room.snapshots[0].values;
    room.snapshots[1].values[0] = -1800;
    room.init(0);
    const char* names[] = {"Dry Level", "Room", "Room HF", "Decay Time", "Decay HF Ratio", "Reflections",
                           "Reflect Delay", "Reverb", "Reverb Delay", "Diffusion", "Density", "HF Reference",
                           "Room LF", "LF Reference"};
    std::vector<uint32_t> indices;
    for (uint32_t i = 0; i < room.parameter_count(); i++) {
        indices.push_back(i);
        room.exposed.emplace_back(hash(names[i]), i);
    }
    for (uint32_t i = 1; i <= 3; i++) {
        room.groups[i].parent = 0;
        room.add_effect(i, -2, false, {});
        room.add_effect(i, 17, i == 2, indices);
    }
    indices[2] = UINT32_MAX;
    room.add_effect(1, 17, false, indices);
    room.add_effect(1, 17, false, {0});
    expect(room.groups[1].reverbs.size() == 1, "invalid reverb parameter tables ignored");
    test_reverb(m, room);
    room.clear_float("Dry Level");
    room.transition({{1, 1}}, 1);
    room.update(.5f);
    expect(!room.groups[1].reverbs.empty() && room.groups[1].reverbs[0].sent[0] == -1200,
           "snapshot transition interpolates dry level in millibels");
}

void test_bus_tap_and_spectrum(audio::Mixer& m) {
    const int rate = m.rate();
    const int block = m.config().block;
    constexpr int kTapBus = 10;
    constexpr int kUntappedBus = 11;
    m.set_bus(kTapBus, 0, 1.0f, 1.0f);
    m.set_bus(kUntappedBus, 0, 1.0f, 1.0f);

    // Untapped and invalid bus IDs must return 0.
    float spec[300]{};
    expect(m.get_bus_spectrum(0, spec, 256, 0) == 0, "bus tap: bus 0 (invalid) returns 0");
    expect(m.get_bus_spectrum(-1, spec, 256, 0) == 0, "bus tap: negative bus returns 0");
    expect(m.get_bus_spectrum(audio::Mixer::kMaxBuses, spec, 256, 0) == 0, "bus tap: out-of-range bus returns 0");
    expect(m.get_bus_spectrum(kUntappedBus, spec, 256, 0) == 0, "bus tap: untapped bus returns 0");
    expect(m.get_bus_spectrum(kTapBus, spec, 256, 0) == 0, "bus tap: bus returns 0 before SetBusTap(true)");

    // Enable tap via Radical.Audio::SetBusTap icall and check Radical.Audio::GetBusSpectrum icall.
    auto set_tap_icall = icall<void (*)(int32_t, bool)>("Radical.Audio::SetBusTap(System.Int32,System.Boolean)");
    auto get_spec_icall =
        icall<int32_t (*)(int32_t, Il2CppArray*, int32_t)>("Radical.Audio::GetBusSpectrum(System.Int32,System.Single[],System.Int32)");
    auto set_key_icall = icall<void (*)(Il2CppString*)>("Radical.Audio::SetFsb5Key(System.String)");
    expect(set_tap_icall && get_spec_icall && set_key_icall,
           "bus tap & fsb5 key icalls are registered");
    if (!set_tap_icall || !get_spec_icall) return;

    set_tap_icall(kTapBus, true);

    // Pure sine wave aligned to exact FFT bin k = 16 (frequency = 16 * rate / 512).
    constexpr int kBin = 16;
    constexpr double kTwoPi = 6.28318530717958647692;
    const int clip_frames = std::max(block * 4, 4096);
    std::vector<int16_t> sine(static_cast<size_t>(clip_frames));
    for (int i = 0; i < clip_frames; i++) {
        const double v = 0.8 * std::sin(kTwoPi * double(kBin) * double(i) / double(audio::Mixer::kBusTapFrames));
        sine[size_t(i)] = int16_t(std::lrint(v * 32767.0));
    }
    auto sine_clip = audio::ClipAudio::from_pcm16("sine_bin16", sine, 1, rate);
    audio::Source s;
    m.set_clip(s, sine_clip);
    m.set_loop(s, true);
    m.set_source_bus(s, kTapBus, 1.0f);
    m.play(s);

    std::vector<float> mix_out(size_t(block) * 2, 0.0f);
    for (int i = 0; i < 4; i++) m.render(mix_out.data(), block);
    m.collect();

    // Rectangular window (0): exact single-bin peak at bin 16 (~A/2 = 0.4), negligible elsewhere.
    std::fill(std::begin(spec), std::end(spec), 99.0f);
    const int n_rect = m.get_bus_spectrum(kTapBus, spec, 300, 0);
    int peak_bin = 0;
    float peak_val = 0.0f;
    float off_peak_max = 0.0f;
    for (int i = 0; i < 256; i++) {
        if (spec[i] > peak_val) {
            peak_val = spec[i];
            peak_bin = i;
        }
    }
    for (int i = 0; i < 256; i++) {
        if (i != kBin) off_peak_max = std::max(off_peak_max, spec[i]);
    }
    bool tail_zeroed = true;
    for (int i = 256; i < 300; i++) {
        if (spec[i] != 0.0f) tail_zeroed = false;
    }
    expect(n_rect == 256, "bus tap: GetBusSpectrum returns min(out_len, 256) == 256");
    expect(peak_bin == kBin && std::fabs(peak_val - 0.4f) < 0.02f && off_peak_max < 1e-3f,
           "bus tap: Rectangular FFT peaks sharply at exact bin 16 (~0.4) with ~0 off-bin leakage");
    expect(tail_zeroed, "bus tap: entries beyond 256 are zeroed when out_len > 256");

    // All standard window functions (1=Triangle, 2=Hamming, 3=Hanning, 4=Blackman, 5=BlackmanHarris) peak at bin 16.
    bool all_windows_ok = true;
    for (int win = 1; win <= 5; win++) {
        float wspec[256]{};
        const int nw = m.get_bus_spectrum(kTapBus, wspec, 256, win);
        int wbin = 0;
        float wpeak = 0.0f;
        float far_max = 0.0f;
        for (int i = 0; i < 256; i++) {
            if (wspec[i] > wpeak) {
                wpeak = wspec[i];
                wbin = i;
            }
            if (std::abs(i - kBin) > 4) far_max = std::max(far_max, wspec[i]);
        }
        if (nw != 256 || wbin != kBin || wpeak < 0.1f || far_max > wpeak * 0.05f) all_windows_ok = false;
    }
    expect(all_windows_ok, "bus tap: Triangle/Hamming/Hanning/Blackman/BlackmanHarris windows all peak sharply at bin 16");

    // Verify GetBusSpectrum icall via mock Il2CppArray with out_len < 256 (e.g. 64).
    {
        struct MockFloatArray {
            uint32_t len;
            float* data;
        };
        float small_out[64]{};
        MockFloatArray arr{64, small_out};
        auto prev_len = il2cpp::il2cpp_array_length;
        auto prev_data = il2cpp::il2cpp_array_data_ptr;
        il2cpp::il2cpp_array_length = [](Il2CppArray* a) { return reinterpret_cast<MockFloatArray*>(a)->len; };
        il2cpp::il2cpp_array_data_ptr = [](Il2CppArray* a) -> void* { return reinterpret_cast<MockFloatArray*>(a)->data; };
        const int32_t written = get_spec_icall(kTapBus, reinterpret_cast<Il2CppArray*>(&arr), 3);
        const int32_t untapped_written = get_spec_icall(kUntappedBus, reinterpret_cast<Il2CppArray*>(&arr), 3);
        il2cpp::il2cpp_array_length = prev_len;
        il2cpp::il2cpp_array_data_ptr = prev_data;
        int ibin = 0;
        float ipeak = 0.0f;
        for (int i = 0; i < 64; i++) {
            if (small_out[i] > ipeak) {
                ipeak = small_out[i];
                ibin = i;
            }
        }
        expect(written == 64 && ibin == kBin && ipeak > 0.15f && untapped_written == 0,
               "bus tap: GetBusSpectrum icall writes min(len, 256), peaks at bin 16, returns 0 on untapped bus");
    }

    // The input tap sees the source sum even with a nonlinear effect and both bus gains in the output path.
    auto input_tap = icall<void (*)(int32_t, bool)>("Radical.Audio::SetBusInputTap(System.Int32,System.Boolean)");
    auto add_distortion = icall<void (*)(int32_t, float)>("Radical.Audio::AddBusDistortion(System.Int32,System.Single)");
    expect(input_tap && add_distortion &&
           icall<int32_t (*)(int32_t, Il2CppArray*, int32_t)>(
               "Radical.Audio::GetBusInputSpectrum(System.Int32,System.Single[],System.Int32)"),
           "input tap and distortion icalls registered");
    if (input_tap && add_distortion) {
        input_tap(kTapBus, true);
        m.set_bus(kTapBus, 0, 0.5f, 0.25f);
        add_distortion(kTapBus, 0.5f);
        m.flush_staged();
        for (int i = 0; i < 3; i++) m.render(mix_out.data(), block);
        expect(m.get_bus_spectrum(kTapBus, spec, 256, 0, true) == 256 &&
                   std::fabs(spec[kBin] - 1.0f) < 0.001f && spec[3 * kBin] < 1e-4f,
               "input tap precedes both gains and distortion");
        double expected_peak = 0.0;
        for (int i = 0; i < 512; ++i) {
            const double w = std::sin(kTwoPi * kBin * i / 512);
            const double x = 0.4 * w;
            expected_peak += 0.25 * 1.5 * x / (0.5 + std::abs(x)) * w / 512;
        }
        expect(m.get_bus_spectrum(kTapBus, spec, 256, 0) == 256 &&
                   std::fabs(spec[kBin] - expected_peak) < 0.001 && spec[3 * kBin] > 0.005f,
               "output tap includes the bus distortion between gains");
        set_tap_icall(kTapBus, false);
        expect(m.get_bus_spectrum(kTapBus, spec, 256, 0, true) == 256, "output disable leaves input tap active");
        set_tap_icall(kTapBus, true);
        m.clear_bus_effects(kTapBus);
        m.set_bus(kTapBus, 0, 1.0f, 1.0f);
        m.stop(s, true);
        std::vector<int16_t> stereo(static_cast<size_t>(clip_frames) * 2, 0);
        for (int i = 0; i < clip_frames; ++i)
            stereo[2 * i] = int16_t(std::lrint(16384.0 * std::sin(kTwoPi * kBin * i / 512)));
        m.set_clip(s, audio::ClipAudio::from_pcm16("left only", stereo, 2, rate));
        m.play(s);
        for (int i = 0; i < 3; ++i) m.render(mix_out.data(), block);
        expect(m.get_bus_spectrum(kTapBus, spec, 256, 0, true) == 256 &&
                   std::fabs(spec[kBin] - 0.6249624f) < 1e-4f,
               "input analyzer measures channel zero independently of the silent right channel");
        expect(m.get_bus_spectrum(kTapBus, spec, 256, 4, true) == 256 &&
                   std::fabs(spec[kBin] - 0.2624838f) < 1e-4f && spec[kBin + 3] < 1e-5f,
               "input analyzer uses a periodic Blackman window");
        expect(m.get_bus_spectrum(kTapBus, spec, 256, 0) == 256 && std::fabs(spec[kBin] - 0.125f) < 1e-4f,
               "output analyzer retains the mono average and original magnitude scale");
        m.stop(s, true);
        m.set_clip(s, audio::ClipAudio::from_pcm16("constant", std::vector<int16_t>(clip_frames, 16384), 1, rate));
        m.play(s);
        for (int i = 0; i < 3; ++i) m.render(mix_out.data(), block);
        expect(m.get_bus_spectrum(kTapBus, spec, 256, 0, true) == 256 && spec[0] == 1.0f,
               "input analyzer clips over-range magnitudes");
        expect(m.get_bus_spectrum(kTapBus, spec, 256, 4, true) == 256 && std::fabs(spec[0] - 0.525f) < 1e-4f,
               "input analyzer applies periodic Blackman gain to DC");
    }

    // Quiet bus returns ~0 after stopping the source and rendering >= 512 silent frames.
    m.stop(s, true);
    for (int i = 0; i < 4; i++) m.render(mix_out.data(), block);
    m.collect();
    float quiet_spec[256]{};
    const int n_quiet = m.get_bus_spectrum(kTapBus, quiet_spec, 256, 0);
    float quiet_max = 0.0f;
    for (float v : quiet_spec) quiet_max = std::max(quiet_max, v);
    expect(n_quiet == 256 && quiet_max < 1e-5f, "bus tap: quiet bus returns ~0 across all bins");

    if (input_tap && add_distortion) {
        expect(m.get_bus_spectrum(kTapBus, quiet_spec, 256, 0, true) == 256 && quiet_spec[kBin] < 1e-5f,
               "input tap flushes stale samples on silence");
        input_tap(kTapBus, false);
        expect(m.get_bus_spectrum(kTapBus, quiet_spec, 256, 0, true) == 0, "input tap disables independently");
    }

    // Disabling tap returns 0 immediately.
    set_tap_icall(kTapBus, false);
    expect(m.get_bus_spectrum(kTapBus, quiet_spec, 256, 0) == 0,
           "bus tap: disabled tap returns 0 immediately");

    // Edge cases: nullptr / out_len <= 0 / out-of-range window_type / NaN+Inf sanitization / concurrent render+read.
    {
        set_tap_icall(kTapBus, true);
        expect(m.get_bus_spectrum(kTapBus, nullptr, 256, 0) == 0, "bus tap: nullptr output returns 0");
        expect(m.get_bus_spectrum(kTapBus, quiet_spec, 0, 0) == 0 && m.get_bus_spectrum(kTapBus, quiet_spec, -4, 0) == 0,
               "bus tap: out_len <= 0 returns 0");
        // Out-of-range window_type falls back cleanly to Rectangular without UB/crash.
        float fallback_spec[256]{};
        expect(m.get_bus_spectrum(kTapBus, fallback_spec, 256, -7) == 256 &&
                   m.get_bus_spectrum(kTapBus, fallback_spec, 256, 99) == 256,
               "bus tap: out-of-range window_type handled safely");

        // Concurrent render() (writer) and get_bus_spectrum() (reader) stress test: every returned bin must be finite
        // and non-negative, and zero tearing/garbage values should occur.
        m.play(s);
        std::atomic<bool> stop_flag{false};
        std::atomic<bool> reader_bad{false};
        std::atomic<int> reader_ok{0};
        std::thread reader([&] {
            float buf[256]{};
            while (!stop_flag.load(std::memory_order_relaxed)) {
                const int n = m.get_bus_spectrum(kTapBus, buf, 256, 3);
                if (n < 0 || n > 256) {
                    reader_bad.store(true, std::memory_order_relaxed);
                    break;
                }
                for (int i = 0; i < n; i++) {
                    if (!std::isfinite(buf[i]) || buf[i] < 0.0f) {
                        reader_bad.store(true, std::memory_order_relaxed);
                        break;
                    }
                }
                if (n == 256) reader_ok.fetch_add(1, std::memory_order_relaxed);
            }
        });
        // A fast mixer can finish all 400 blocks before the reader gets its
        // first time slice. Require a successful read between render calls.
        m.render(mix_out.data(), block);
        const int before = reader_ok.load();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (reader_ok.load() == before && !reader_bad.load() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();
        for (int i = 1; i < 400; i++) m.render(mix_out.data(), block);
        stop_flag.store(true, std::memory_order_relaxed);
        reader.join();
        m.stop(s, true);
        m.collect();
        expect(reader_ok.load() > before, "bus tap: reader made progress during playback");
        expect(!reader_bad.load(),
               "bus tap: concurrent render() + get_bus_spectrum() stress returns finite non-negative spectra");
        set_tap_icall(kTapBus, false);
    }

    // Also exercise Radical.Audio::SetFsb5Key icall + audio::set_fsb5_key end-to-end with encrypted bank file.
    if (set_key_icall) {
        namespace fs = std::filesystem;
        std::error_code ec;
        const fs::path tmp = fs::temp_directory_path(ec) / "radical_audio_mixer_fsb5_key_test";
        fs::remove_all(tmp, ec);
        fs::create_directories(tmp / "StreamingAssets", ec);

        // Build a minimal 1-subsound PCM16 FSB5 bank and encrypt it with a synthetic key.
        auto put32 = [](std::vector<uint8_t>& b, uint32_t v) {
            for (int i = 0; i < 4; i++) b.push_back(uint8_t(v >> (8 * i)));
        };
        auto put64 = [](std::vector<uint8_t>& b, uint64_t v) {
            for (int i = 0; i < 8; i++) b.push_back(uint8_t(v >> (8 * i)));
        };
        std::vector<uint8_t> pcm_bytes(64 * 2);
        for (int i = 0; i < 64; i++) {
            const int16_t v = 16384;
            pcm_bytes[size_t(2 * i)] = uint8_t(v & 0xff);
            pcm_bytes[size_t(2 * i + 1)] = uint8_t((uint16_t(v) >> 8) & 0xff);
        }
        std::vector<uint8_t> fsb;
        fsb.insert(fsb.end(), {'F', 'S', 'B', '5'});
        put32(fsb, 1);  // version
        put32(fsb, 1);  // 1 sound
        put32(fsb, 8);  // sample_headers
        put32(fsb, 0);  // name_table
        put32(fsb, uint32_t(pcm_bytes.size()));
        put32(fsb, uint32_t(audio::Codec::PCM16));
        fsb.resize(0x3c, 0);
        const uint64_t packed = (9ull << 1) | (0ull << 5) | (0ull << 7) | (64ull << 34);
        put64(fsb, packed);
        fsb.insert(fsb.end(), pcm_bytes.begin(), pcm_bytes.end());

        const std::string test_key = "icall-test-key!";
        auto bitrev = [](uint8_t b) {
            uint8_t r = 0;
            for (int i = 0; i < 8; i++) {
                r = uint8_t((r << 1) | (b & 1u));
                b >>= 1;
            }
            return r;
        };
        std::vector<uint8_t> enc(fsb.size());
        for (size_t i = 0; i < fsb.size(); i++)
            enc[i] = bitrev(uint8_t(fsb[i] ^ uint8_t(test_key[i % test_key.size()])));

        const fs::path bank_path = tmp / "StreamingAssets" / "enc.bank";
        {
            std::ofstream f(bank_path, std::ios::binary | std::ios::trunc);
            f.write(reinterpret_cast<const char*>(enc.data()), std::streamsize(enc.size()));
        }

        const std::string prev_sa = player::state.streaming_assets_path;
        const std::string prev_data = player::state.data_path;
        player::state.streaming_assets_path = (tmp / "StreamingAssets").generic_string();
        player::state.data_path = tmp.generic_string();

        audio::set_fsb5_key({});
        expect(audio::create_fsb5_clip("enc.bank", 0, false) == nullptr,
               "SetFsb5Key: encrypted bank rejected when no key is set");
        Span key_span(test_key.c_str());
        set_key_icall(reinterpret_cast<Il2CppString*>(&key_span));
        AudioClip* c_mem = audio::create_fsb5_clip("enc.bank", 0, false);
        AudioClip* c_str = audio::create_fsb5_clip("enc.bank", 0, true);
        expect(c_mem != nullptr && c_str != nullptr,
               "SetFsb5Key icall: encrypted bank opens for both CompressedInMemory and Streaming");
        if (c_mem) {
            auto ca = audio::clip_audio(c_mem);
            auto dec = ca ? ca->open(0) : nullptr;
            float smp[4]{};
            expect(dec && dec->read(smp, 4) == 4 && std::fabs(smp[0] - 0.5f) < 1e-3f,
                   "SetFsb5Key icall: decrypted clip decodes exact expected PCM16 sample (+0.5)");
            audio::release_fsb5_clip(c_mem);
        }
        if (c_str) {
            auto ca = audio::clip_audio(c_str);
            expect(ca && ca->read(), "SetFsb5Key icall: decrypted streaming clip reads cleanly");
            auto dec = ca ? ca->open(0) : nullptr;
            float smp[4]{};
            expect(dec && dec->read(smp, 4) == 4 && std::fabs(smp[0] - 0.5f) < 1e-3f,
                   "SetFsb5Key icall: decrypted streaming clip decodes exact expected PCM16 sample (+0.5)");
            audio::release_fsb5_clip(c_str);
        }
        // Clearing key via null invalidates cached bank entries so re-opening encrypted bank fails.
        set_key_icall(nullptr);
        expect(audio::create_fsb5_clip("enc.bank", 0, false) == nullptr,
               "SetFsb5Key(null): clears key and invalidates cached encrypted bank");

        player::state.streaming_assets_path = prev_sa;
        player::state.data_path = prev_data;
        fs::remove_all(tmp, ec);
    }
}

}  // namespace

RADICAL_TEST_MAIN(int argc, char** argv) {
    radical::test::set_env("RADICAL_AUDIO", "null");
    radical::test::set_env("RADICAL_AUDIO_CLOCK", "frames");
    radical::test::set_env("RADICAL_AUDIO_REVERB", "full");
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

    // Unity semantics: GameObject.SetActive(false) and AudioSource.enabled = false immediately stop active
    // voices (main and one-shots), and Play / PlayDelayed / PlayScheduled / PlayOneShot are ignored while
    // disabled or inactive in the hierarchy.
    using PlayDelay = void (*)(intptr_t, double);
    using PlayOneShot = void (*)(intptr_t, intptr_t, float);
    auto play_delay = icall<PlayDelay>("UnityEngine.AudioSource::Play_Injected(System.IntPtr,System.Double)");
    auto play_oneshot =
        icall<PlayOneShot>("UnityEngine.AudioSource::PlayOneShotHelper_Injected(System.IntPtr,System.IntPtr,System.Single)");
    expect(play_delay && play_oneshot, "Play_Injected and PlayOneShotHelper_Injected resolve");
    if (play_delay && play_oneshot) {
        const auto ha = reinterpret_cast<intptr_t>(a);
        const auto hd = reinterpret_cast<intptr_t>(d);
        const auto hclip = reinterpret_cast<intptr_t>(clip);
        // Deactivating GameObject stops active voice immediately.
        expect(m->is_playing(a->source), "a is playing before SetActive(false)");
        player::set_active(go_a, false);
        expect(!m->is_playing(a->source), "GameObject.SetActive(false) immediately stops active voice");
        // Play / PlayDelayed / PlayScheduled / PlayOneShot on inactive GameObject are ignored.
        play(ha, 0);
        expect(!m->is_playing(a->source), "Play() on inactive GameObject is ignored");
        play_delay(ha, -0.1);
        expect(!m->is_playing(a->source), "PlayDelayed() on inactive GameObject is ignored");
        play_delay(ha, m->dsp_time() + 0.1);
        expect(!m->is_playing(a->source), "PlayScheduled() on inactive GameObject is ignored");
        play_oneshot(ha, hclip, 1.0f);
        expect(!m->is_playing(a->source), "PlayOneShot() on inactive GameObject is ignored");

        // Deactivating parent GameObject immediately stops active child AudioSource.
        expect(m->is_playing(d->source), "child d is playing before parent SetActive(false)");
        player::set_active(parent, false);
        expect(!m->is_playing(d->source), "parent SetActive(false) immediately stops active child AudioSource");
        play(hd, 0);
        expect(!m->is_playing(d->source), "Play() on child of inactive parent is ignored");

        // Disabling AudioSource (enabled = false) immediately stops active voice and blocks Play*().
        player::set_active(go_a, true);
        a->play_on_awake = false;
        play(ha, 0);
        expect(m->is_playing(a->source), "Play() succeeds after GameObject re-activated");
        player::set_behaviour_enabled(a, false);
        expect(!m->is_playing(a->source), "AudioSource.enabled = false immediately stops active voice");
        play(ha, 0);
        play_delay(ha, -0.1);
        play_oneshot(ha, hclip, 1.0f);
        expect(!m->is_playing(a->source), "Play / PlayDelayed / PlayOneShot on disabled AudioSource are ignored");
        player::set_behaviour_enabled(a, true);
        play(ha, 0);
        expect(m->is_playing(a->source), "Play() succeeds once AudioSource is re-enabled");
    }

    m->stop(a->source);
    m->stop(d->source);
    test_room(*m, argc, argv);
    test_direct_bindings(mx, groups[1], src);
    test_bus_tap_and_spectrum(*m);

    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    std::fflush(stdout);
    std::_Exit(g_failures ? 1 : 0);
}

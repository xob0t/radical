// Unity's AudioMixer: the AudioMixer, AudioMixerGroup and AudioMixerSnapshot assets, their parameters, and the
// routing of AudioSources through a group's chain onto the mixer's buses (mixer.h, "bus routing").
//
// What a build stores (class ids 241, 243 and 245; the editor's AudioMixerController, AudioMixerGroupController and
// AudioMixerSnapshotController): the mixer's m_MixerConstant holds every group (its parent, the indices of its volume
// and pitch among the mixer's parameters, mute), every effect, every snapshot (a value for each parameter, by name
// hash), and the exposed parameters (name hash -> parameter index). Names hash with CRC-32. The group and snapshot
// objects carry their GUIDs, which find their index in the constant.
//
// What plays: each group becomes a bus of the mixer (Mixer::set_bus) the first time a source plays through it, with
// its parent group's bus as its parent; a mixer's master group goes to the group its m_OutputGroup names (another
// mixer's), or to the listener. A group's volume (dB) is the bus gain, its pitch the bus pitch (Mixer::set_bus_pitch,
// which multiplies the pitch of every voice in the bus and the buses under it), mute silences it. Snapshots set the
// parameters: the start snapshot at load, TransitionTo / TransitionToSnapshots interpolate to a snapshot (or a
// weighted blend of them) over a time, per parameter with the snapshot's transition curve. SetFloat overrides an
// exposed parameter until ClearFloat. update() advances transitions once a frame, by Time.deltaTime or the unscaled
// delta (the mixer's updateMode) and sends what changed to the buses.
//
// On PC, SFX Reverb runs on the group bus with the snapshot's levels and timing. Other serialized effects,
// sends, parallel wet mixing, solo and suspension remain unsupported. A group that runs out of free buses
// plays through its nearest parent with a bus (logged once).
//
// Main thread only.
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "core/object.h"

namespace radical::audio {

struct ReverbParams;
// Unity SFX Reverb levels (mB), timing (seconds), diffusion, density and frequency references.
ReverbParams unity_reverb_params(const std::array<float, 14>& values);

struct MixerGuid {
    uint32_t d[4] = {0, 0, 0, 0};
    bool operator==(const MixerGuid& o) const { return d[0] == o.d[0] && d[1] == o.d[1] && d[2] == o.d[2] && d[3] == o.d[3]; }
};

class AudioMixer;

class AudioMixerGroup final : public Object {
public:
    AudioMixerGroup() : Object(ClassID::AudioMixerGroup, DeferRegister{}) { register_object(); }
    ~AudioMixerGroup() override { begin_destroy(); }
    int32_t mixer_id = 0;  // its AudioMixer's instance id
    MixerGuid guid;
    // Its mixer, live, or null.
    AudioMixer* mixer() const;
    // Its index among the mixer's groups, or -1.
    int index() const;
};

class AudioMixerSnapshot final : public Object {
public:
    AudioMixerSnapshot() : Object(ClassID::AudioMixerSnapshot, DeferRegister{}) { register_object(); }
    ~AudioMixerSnapshot() override { begin_destroy(); }
    int32_t mixer_id = 0;
    MixerGuid guid;
    AudioMixer* mixer() const;
    int index() const;
};

class AudioMixer final : public Object {
public:
    AudioMixer();
    ~AudioMixer() override;
    void on_retire() override;

    struct SfxReverb {
        static constexpr size_t kParameters = 14;
        std::array<uint32_t, kParameters> indices;
        std::array<float, kParameters> sent = {};
    };
    struct Group {
        std::string name;
        MixerGuid guid;
        int parent = -1;                 // index, -1 for the master group
        uint32_t volume = UINT32_MAX;    // parameter indices
        uint32_t pitch = UINT32_MAX;
        bool mute = false;
        bool bypass_effects = false;
        bool post_fader = false;  // attenuation follows the reverb
        std::vector<SfxReverb> reverbs;
        int32_t object_id = 0;           // the AudioMixerGroup's instance id, 0 if it isn't loaded
        int bus = 0;                     // the bus it plays through, 0 until a source plays through it
        float sent_gain = -1, sent_pitch = -1;  // what the bus was last given
        int sent_parent = -1;
    };
    struct Snapshot {
        std::string name;
        uint32_t name_hash = 0;
        MixerGuid guid;
        std::vector<float> values;      // one per parameter
        std::vector<uint8_t> curves;    // one per parameter: TransitionCurve
        int32_t object_id = 0;
    };
    enum class TransitionCurve : uint8_t { Linear, Smoothstep, Squared, SquareRoot, BrickwallStart, BrickwallEnd };

    std::vector<Group> groups;
    std::vector<Snapshot> snapshots;
    std::vector<std::pair<uint32_t, uint32_t>> exposed;  // name hash, parameter index
    int32_t output_group_id = 0;  // the AudioMixerGroup this mixer plays into (0: the listener)
    int update_mode = 0;          // AudioMixerUpdateMode: 0 Normal (scaled time), 1 UnscaledTime

    // --- Parameters ---
    size_t parameter_count() const { return current_.size(); }
    // The parameter's value now: an override (SetFloat), else the snapshots'.
    float value(uint32_t index) const;
    int find_snapshot(const std::string& name) const;
    int find_exposed(const std::string& name) const;  // parameter index, or -1
    // Moves to a blend of snapshots (weights need not sum to 1) over `seconds`.
    void transition(const std::vector<std::pair<int, float>>& weighted, float seconds);
    bool set_float(const std::string& name, float v);
    bool clear_float(const std::string& name);
    bool get_float(const std::string& name, float& v) const;
    // Groups whose path from the master ("Master/Music/...") contains `sub_path` (case-insensitive).
    std::vector<int> find_matching_groups(const std::string& sub_path) const;
    // The group's gain to the listener: its volume times its parents' (and the mixers' it plays into).
    float audibility(int group) const;

    // --- Playback ---
    // The bus a source in `group` plays into, made now with its parents' if needed (starts the engine). 0: the
    // listener.
    int bus_for(int group);
    // Advances transitions by `dt` and sends what changed to the buses.
    void update(float dt);
    void set_output_group(int32_t group_id);

    // Values loaded from the data, before the first snapshot: the start snapshot's.
    void init(int start_snapshot);
    // Serialized EffectConstants, in chain order, after init() determines the parameter count.
    void add_effect(uint32_t group, int type, bool bypass, const std::vector<uint32_t>& indices);

private:
    float group_gain(int group) const;
    float group_pitch(int group) const;
    void sync();  // sends changed gains, pitches and parents to the buses
    int parent_bus(int group);

    std::vector<float> current_;  // the snapshots' values now
    std::vector<float> from_, to_;
    std::vector<uint8_t> curves_;
    std::vector<uint8_t> overridden_;
    std::vector<float> override_;
    float elapsed_ = 0, duration_ = 0;
    bool transitioning_ = false;
    bool dirty_ = true;
    bool effects_dirty_ = false;
    mutable int depth_ = 0;  // recursion guard for bus_for and audibility (mixers routed into each other)
};

// Advances every live mixer's transitions (main thread, once a frame).
void update_mixers(float delta_time, float unscaled_delta_time);
// The bus for a source routed to `group_id` (an AudioMixerGroup's instance id); 0 if none or not live.
int bus_for_group(int32_t group_id);

}  // namespace radical::audio

namespace radical {
RADICAL_OBJECT_CAST_CLASS_ID(audio::AudioMixer, ClassID::AudioMixer);
RADICAL_OBJECT_CAST_CLASS_ID(audio::AudioMixerGroup, ClassID::AudioMixerGroup);
RADICAL_OBJECT_CAST_CLASS_ID(audio::AudioMixerSnapshot, ClassID::AudioMixerSnapshot);
}  // namespace radical

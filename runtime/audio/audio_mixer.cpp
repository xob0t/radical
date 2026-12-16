#include "audio/audio_mixer.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>

#include "assets/assets.h"
#include "audio/audio.h"
#include "audio/decoder.h"
#include "core/log.h"
#include "serialize/asset_db.h"
#include "serialize/classes.h"

namespace radical::audio {

namespace {

namespace ser = serialize;
namespace u = serialize::unity;

std::vector<AudioMixer*> g_mixers;  // live mixers, in load order
// Groups and mixers chained deeper than this (only bad data: a cycle) play into the listener.
constexpr int kMaxDepth = 64;

// Unity's attenuation range: -80 dB and below is silence.
float db_to_gain(float db) {
    if (!std::isfinite(db) || db <= -80.0f) return 0.0f;
    return std::pow(10.0f, std::min(db, 20.0f) / 20.0f);
}

}  // namespace

// Unity's type 17 parameter slots, measured with individually exposed controls in a 2020.3 player.
ReverbParams unity_reverb_params(const std::array<float, 14>& values) {
    const auto& [dry, room, room_hf, decay, ratio, reflections, early, late, delay, diffusion, density,
                 hf_ref, room_lf, lf_ref] = values;
    ReverbParams p;
    p.independent_levels = true;
    p.dry_db = dry * 0.01f;
    p.wet_db = room * 0.01f;
    p.reflections_db = reflections * 0.01f;
    p.late_db = late * 0.01f;
    p.decay_ms = decay * 1000.0f;
    p.hf_decay_ratio = ratio * 100.0f;
    p.early_delay_ms = early * 1000.0f;
    p.late_delay_ms = delay * 1000.0f;
    p.diffusion = diffusion;
    p.density = density;
    p.hf_reference_hz = hf_ref;
    p.low_shelf_gain_db = room_lf * 0.01f;
    p.low_shelf_hz = lf_ref;
    // Approximate Room HF with the tank's wet input pole. At -3000 mB and 5 kHz the measured
    // broadband impulse loses about 15 dB, corresponding to a corner near 500 Hz at 48 kHz.
    if (room_hf < 0.0f) {
        const float r = std::pow(10.0f, room_hf / 3000.0f);
        p.high_cut_hz = hf_ref * r / std::sqrt(std::max(1.0f - r * r, 1e-6f));
    }
    return p;
}

namespace {

void set_group_bus(Mixer& mx, AudioMixer::Group& g, int parent, float gain) {
    mx.set_bus(g.bus, parent, g.post_fader ? 1.0f : gain, g.post_fader ? gain : 1.0f);
    g.sent_gain = gain;
    g.sent_parent = parent;
}

void sync_reverbs(Mixer& mx, const AudioMixer& mixer, AudioMixer::Group& g, bool first) {
    if (g.reverbs.empty()) return;
    bool changed = first;
    for (auto& fx : g.reverbs) {
        for (size_t i = 0; i < fx.indices.size(); i++) {
            const float v = mixer.value(fx.indices[i]);
            if (fx.sent[i] != v) changed = true;
            fx.sent[i] = v;
        }
    }
    if (!changed) return;
    mx.clear_bus_effects(g.bus, false);  // preserve delay lines across automation
    for (const auto& fx : g.reverbs) {
        Mixer::BusEffect effect;
        effect.kind = Mixer::BusEffect::Kind::Reverb;
        effect.reverb = unity_reverb_params(fx.sent);
        mx.add_bus_effect(g.bus, effect);
    }
}

uint32_t name_hash(const std::string& s) { return crc32(reinterpret_cast<const uint8_t*>(s.data()), s.size()); }

float curve(AudioMixer::TransitionCurve c, float t) {
    switch (c) {
        case AudioMixer::TransitionCurve::Smoothstep: return t * t * (3.0f - 2.0f * t);
        case AudioMixer::TransitionCurve::Squared: return t * t;
        case AudioMixer::TransitionCurve::SquareRoot: return std::sqrt(t);
        case AudioMixer::TransitionCurve::BrickwallStart: return t > 0.0f ? 1.0f : 0.0f;
        case AudioMixer::TransitionCurve::BrickwallEnd: return t >= 1.0f ? 1.0f : 0.0f;
        default: return t;
    }
}

// Bus ids for groups, from the top down: a port's own buses (Radical.Audio.SetBus) count up from 1.
int allocate_bus(Mixer* m) {
    for (int id = Mixer::kMaxBuses - 1; id > 0; id--)
        if (!m->bus_allocated(id)) return id;
    return 0;
}

// --- Loading ------------------------------------------------------------------------------------------------------

#define FLD(T, path, kind, m) RADICAL_SER_FIELD_OPT(T, path, kind, m)
#define TABLE(T, name, fields) const ser::FieldTable T = {name, fields, sizeof(fields) / sizeof(fields[0])}

const ser::Field kF32Elem[] = {{"", ser::FieldKind::F32, 0}};
const ser::FieldTable kF32Table = {"float", kF32Elem, 1};
const ser::ArrayOps kF32Vec = {&kF32Table, ser::vec_resize<std::vector<float>>, ser::vec_at<std::vector<float>>};
const ser::Field kU32Elem[] = {{"", ser::FieldKind::U32, 0}};
const ser::FieldTable kU32Table = {"uint", kU32Elem, 1};
const ser::ArrayOps kU32Vec = {&kU32Table, ser::vec_resize<std::vector<uint32_t>>, ser::vec_at<std::vector<uint32_t>>};
const ser::Field kPPtrElem[] = {{"", ser::FieldKind::Struct, 0, &u::PPtr::kFields}};
const ser::FieldTable kPPtrTable = {"PPtr", kPPtrElem, 1};
const ser::ArrayOps kPPtrVec = {&kPPtrTable, ser::vec_resize<std::vector<u::PPtr>>, ser::vec_at<std::vector<u::PPtr>>};

struct GuidData {
    uint32_t d[4] = {0, 0, 0, 0};
};
const ser::Field kGuidFields[] = {
    {"data[0]", ser::FieldKind::U32, RADICAL_SER_OFF(GuidData, d) + 0},
    {"data[1]", ser::FieldKind::U32, RADICAL_SER_OFF(GuidData, d) + 4},
    {"data[2]", ser::FieldKind::U32, RADICAL_SER_OFF(GuidData, d) + 8},
    {"data[3]", ser::FieldKind::U32, RADICAL_SER_OFF(GuidData, d) + 12},
};
TABLE(kGuidTable, "GUID", kGuidFields);
const ser::ArrayOps kGuidVec = {&kGuidTable, ser::vec_resize<std::vector<GuidData>>, ser::vec_at<std::vector<GuidData>>};

MixerGuid guid_of(const GuidData& g) {
    MixerGuid r;
    for (int i = 0; i < 4; i++) r.d[i] = g.d[i];
    return r;
}

struct GroupConstData {
    int32_t parent = -1;
    uint32_t volume = UINT32_MAX, pitch = UINT32_MAX;
    bool mute = false, bypass = false;
};
const ser::Field kGroupConstFields[] = {
    FLD(GroupConstData, "parentConstantIndex", I32, parent),
    FLD(GroupConstData, "volumeIndex", U32, volume),
    FLD(GroupConstData, "pitchIndex", U32, pitch),
    FLD(GroupConstData, "mute", Bool, mute),
    FLD(GroupConstData, "bypassEffects", Bool, bypass),
};
TABLE(kGroupConstTable, "GroupConstant", kGroupConstFields);
const ser::ArrayOps kGroupConstVec = {&kGroupConstTable, ser::vec_resize<std::vector<GroupConstData>>,
                                      ser::vec_at<std::vector<GroupConstData>>};

#if !defined(__vita__)
struct EffectConstData {
    int32_t type = -1;
    uint32_t group = UINT32_MAX;
    bool bypass = false;
    std::vector<uint32_t> indices;
};
const ser::Field kEffectConstFields[] = {
    FLD(EffectConstData, "type", I32, type),
    FLD(EffectConstData, "groupConstantIndex", U32, group),
    FLD(EffectConstData, "bypass", Bool, bypass),
    RADICAL_SER_ARRAY_OPT(EffectConstData, "parameterIndices", indices, &kU32Vec),
};
TABLE(kEffectConstTable, "EffectConstant", kEffectConstFields);
const ser::ArrayOps kEffectConstVec = {&kEffectConstTable, ser::vec_resize<std::vector<EffectConstData>>,
                                      ser::vec_at<std::vector<EffectConstData>>};
#endif

struct SnapshotConstData {
    uint32_t name_hash = 0;
    std::vector<float> values;
    std::vector<uint32_t> transition_types, transition_indices;
};
const ser::Field kSnapshotConstFields[] = {
    FLD(SnapshotConstData, "nameHash", U32, name_hash),
    RADICAL_SER_ARRAY_OPT(SnapshotConstData, "values", values, &kF32Vec),
    RADICAL_SER_ARRAY_OPT(SnapshotConstData, "transitionTypes", transition_types, &kU32Vec),
    RADICAL_SER_ARRAY_OPT(SnapshotConstData, "transitionIndices", transition_indices, &kU32Vec),
};
TABLE(kSnapshotConstTable, "SnapshotConstant", kSnapshotConstFields);
const ser::ArrayOps kSnapshotConstVec = {&kSnapshotConstTable, ser::vec_resize<std::vector<SnapshotConstData>>,
                                         ser::vec_at<std::vector<SnapshotConstData>>};

#define MC "m_MixerConstant."
struct MixerData {
    std::string name;
    u::PPtr output_group, master_group, start_snapshot;
    std::vector<u::PPtr> snapshots;
    int32_t update_mode = 0;
    std::vector<GroupConstData> groups;
#if !defined(__vita__)
    std::vector<EffectConstData> effects;
#endif
    std::vector<GuidData> group_guids, snapshot_guids;
    std::vector<SnapshotConstData> snapshot_consts;
    std::vector<uint8_t> group_names, snapshot_names;
    std::vector<uint32_t> exposed_names, exposed_indices;
};
const ser::Field kMixerFields[] = {
    FLD(MixerData, "m_Name", String, name),
    RADICAL_SER_STRUCT_OPT(MixerData, "m_OutputGroup", output_group, &u::PPtr::kFields),
    RADICAL_SER_STRUCT_OPT(MixerData, "m_MasterGroup", master_group, &u::PPtr::kFields),
    RADICAL_SER_ARRAY_OPT(MixerData, "m_Snapshots", snapshots, &kPPtrVec),
    RADICAL_SER_STRUCT_OPT(MixerData, "m_StartSnapshot", start_snapshot, &u::PPtr::kFields),
    FLD(MixerData, "m_UpdateMode", I32, update_mode),
    RADICAL_SER_ARRAY_OPT(MixerData, MC "groups", groups, &kGroupConstVec),
#if !defined(__vita__)
    RADICAL_SER_ARRAY_OPT(MixerData, MC "effects", effects, &kEffectConstVec),
#endif
    RADICAL_SER_ARRAY_OPT(MixerData, MC "groupGUIDs", group_guids, &kGuidVec),
    RADICAL_SER_ARRAY_OPT(MixerData, MC "snapshots", snapshot_consts, &kSnapshotConstVec),
    RADICAL_SER_ARRAY_OPT(MixerData, MC "snapshotGUIDs", snapshot_guids, &kGuidVec),
    FLD(MixerData, MC "groupNameBuffer", Bytes, group_names),
    FLD(MixerData, MC "snapshotNameBuffer", Bytes, snapshot_names),
    RADICAL_SER_ARRAY_OPT(MixerData, MC "exposedParameterNames", exposed_names, &kU32Vec),
    RADICAL_SER_ARRAY_OPT(MixerData, MC "exposedParameterIndices", exposed_indices, &kU32Vec),
};
#undef MC
TABLE(kMixerTable, "AudioMixer", kMixerFields);

struct GroupData {
    std::string name;
    u::PPtr mixer;
    GuidData guid;
    std::vector<u::PPtr> children;
};
const ser::Field kGroupFields[] = {
    FLD(GroupData, "m_Name", String, name),
    RADICAL_SER_STRUCT_OPT(GroupData, "m_AudioMixer", mixer, &u::PPtr::kFields),
    RADICAL_SER_STRUCT_OPT(GroupData, "m_GroupID", guid, &kGuidTable),
    RADICAL_SER_ARRAY_OPT(GroupData, "m_Children", children, &kPPtrVec),
};
TABLE(kGroupTable, "AudioMixerGroup", kGroupFields);

struct SnapshotData {
    std::string name;
    u::PPtr mixer;
    GuidData guid;
};
const ser::Field kSnapshotFields[] = {
    FLD(SnapshotData, "m_Name", String, name),
    RADICAL_SER_STRUCT_OPT(SnapshotData, "m_AudioMixer", mixer, &u::PPtr::kFields),
    RADICAL_SER_STRUCT_OPT(SnapshotData, "m_SnapshotID", guid, &kGuidTable),
};
TABLE(kSnapshotTable, "AudioMixerSnapshot", kSnapshotFields);
#undef FLD
#undef TABLE

// Names from a buffer of NUL-terminated strings, in order.
std::vector<std::string> split_names(const std::vector<uint8_t>& buf) {
    std::vector<std::string> out;
    std::string cur;
    for (uint8_t c : buf) {
        if (c == 0) {
            out.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(char(c));
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

// Mixer assets stay loaded (as an FSB5 clip of CreateFsb5Clip does): sources and other mixers refer to them by id, and
// their buses can't be given back to the mixer.
constexpr uint16_t kDontUnloadUnusedAsset = 32;

int32_t load_id(ser::ObjectHandle h, const u::PPtr& p) {
    if (p.null()) return 0;
    Object* o = assets::load(h.file, p);
    return o ? o->instance_id : 0;
}

Object* load_mixer(ser::ObjectHandle h) {
    MixerData d;
    if (!assets::db().load_into(h, kMixerTable, &d)) return nullptr;
    auto* m = new AudioMixer();
    m->managed_class = assets::engine_class(int32_t(ClassID::AudioMixer));
    m->name = d.name;
    m->hide_flags = kDontUnloadUnusedAsset;
    m->update_mode = d.update_mode;
    const std::vector<std::string> group_names = split_names(d.group_names);
    m->groups.resize(d.groups.size());
    for (size_t i = 0; i < d.groups.size(); i++) {
        AudioMixer::Group& g = m->groups[i];
        const GroupConstData& c = d.groups[i];
        g.parent = c.parent >= 0 && size_t(c.parent) < d.groups.size() && size_t(c.parent) != i ? c.parent : -1;
        g.volume = c.volume;
        g.pitch = c.pitch;
        g.mute = c.mute;
        g.bypass_effects = c.bypass;
        if (i < d.group_guids.size()) g.guid = guid_of(d.group_guids[i]);
        if (i < group_names.size()) g.name = group_names[i];
    }
    const std::vector<std::string> snapshot_names = split_names(d.snapshot_names);
    size_t params = 0;
    for (const SnapshotConstData& s : d.snapshot_consts) params = std::max(params, s.values.size());
    m->snapshots.resize(d.snapshot_consts.size());
    for (size_t i = 0; i < d.snapshot_consts.size(); i++) {
        AudioMixer::Snapshot& s = m->snapshots[i];
        const SnapshotConstData& c = d.snapshot_consts[i];
        s.name_hash = c.name_hash;
        s.values = c.values;
        s.values.resize(params, 0.0f);
        s.curves.assign(params, uint8_t(AudioMixer::TransitionCurve::Linear));
        for (size_t k = 0; k < c.transition_indices.size() && k < c.transition_types.size(); k++)
            if (c.transition_indices[k] < params && c.transition_types[k] <= 5)
                s.curves[c.transition_indices[k]] = uint8_t(c.transition_types[k]);
        if (i < d.snapshot_guids.size()) s.guid = guid_of(d.snapshot_guids[i]);
        if (i < snapshot_names.size()) s.name = snapshot_names[i];
    }
    for (size_t i = 0; i < d.exposed_names.size() && i < d.exposed_indices.size(); i++)
        if (d.exposed_indices[i] < params) m->exposed.push_back({d.exposed_names[i], d.exposed_indices[i]});
    // The start snapshot's values, before the objects that refer back to the mixer load.
    int start = m->snapshots.empty() ? -1 : 0;
    if (!d.start_snapshot.null()) {
        for (size_t i = 0; i < d.snapshots.size(); i++)
            if (d.snapshots[i].path_id == d.start_snapshot.path_id && d.snapshots[i].file_id == d.start_snapshot.file_id)
                start = int(i) < int(m->snapshots.size()) ? int(i) : start;
    }
    m->init(start);
#if !defined(__vita__)
    for (const auto& fx : d.effects) m->add_effect(fx.group, fx.type, fx.bypass, fx.indices);
#endif
    assets::adopt(h, m);
    // The group and snapshot objects attach themselves to the mixer (their GUIDs find their index).
    load_id(h, d.master_group);
    for (const u::PPtr& p : d.snapshots) load_id(h, p);
    m->output_group_id = load_id(h, d.output_group);
    return m;
}

Object* load_group(ser::ObjectHandle h) {
    GroupData d;
    if (!assets::db().load_into(h, kGroupTable, &d)) return nullptr;
    auto* g = new AudioMixerGroup();
    g->managed_class = assets::engine_class(int32_t(ClassID::AudioMixerGroup));
    g->name = d.name;
    g->hide_flags = kDontUnloadUnusedAsset;
    g->guid = guid_of(d.guid);
    assets::adopt(h, g);
    g->mixer_id = load_id(h, d.mixer);
    if (AudioMixer* m = g->mixer()) {
        for (AudioMixer::Group& mg : m->groups)
            if (mg.guid == g->guid) {
                mg.object_id = g->instance_id;
                if (!g->name.empty()) mg.name = g->name;
            }
    }
    for (const u::PPtr& c : d.children) load_id(h, c);
    return g;
}

Object* load_snapshot(ser::ObjectHandle h) {
    SnapshotData d;
    if (!assets::db().load_into(h, kSnapshotTable, &d)) return nullptr;
    auto* s = new AudioMixerSnapshot();
    s->managed_class = assets::engine_class(int32_t(ClassID::AudioMixerSnapshot));
    s->name = d.name;
    s->hide_flags = kDontUnloadUnusedAsset;
    s->guid = guid_of(d.guid);
    assets::adopt(h, s);
    s->mixer_id = load_id(h, d.mixer);
    if (AudioMixer* m = s->mixer()) {
        for (AudioMixer::Snapshot& ms : m->snapshots)
            if (ms.guid == s->guid) {
                ms.object_id = s->instance_id;
                if (!s->name.empty()) ms.name = s->name;
            }
    }
    return s;
}

const bool g_registered = (assets::register_factory(ClassID::AudioMixer, load_mixer),
                           assets::register_factory(ClassID::AudioMixerGroup, load_group),
                           assets::register_factory(ClassID::AudioMixerSnapshot, load_snapshot), true);

}  // namespace

// --- Groups and snapshots -----------------------------------------------------------------------------------------

AudioMixer* AudioMixerGroup::mixer() const {
    Object* o = mixer_id ? find_object(mixer_id) : nullptr;
    auto* m = o ? fast_object_cast<AudioMixer>(o) : nullptr;
    return m && !m->destroyed ? m : nullptr;
}

int AudioMixerGroup::index() const {
    if (AudioMixer* m = mixer())
        for (size_t i = 0; i < m->groups.size(); i++)
            if (m->groups[i].guid == guid) return int(i);
    return -1;
}

AudioMixer* AudioMixerSnapshot::mixer() const {
    Object* o = mixer_id ? find_object(mixer_id) : nullptr;
    auto* m = o ? fast_object_cast<AudioMixer>(o) : nullptr;
    return m && !m->destroyed ? m : nullptr;
}

int AudioMixerSnapshot::index() const {
    if (AudioMixer* m = mixer())
        for (size_t i = 0; i < m->snapshots.size(); i++)
            if (m->snapshots[i].guid == guid) return int(i);
    return -1;
}

// --- AudioMixer ---------------------------------------------------------------------------------------------------

AudioMixer::AudioMixer() : Object(ClassID::AudioMixer, DeferRegister{}) {
    register_object();
    g_mixers.push_back(this);
}

AudioMixer::~AudioMixer() {
    begin_destroy();
    if (!retired_) g_mixers.erase(std::remove(g_mixers.begin(), g_mixers.end(), this), g_mixers.end());
}

void AudioMixer::on_retire() { g_mixers.erase(std::remove(g_mixers.begin(), g_mixers.end(), this), g_mixers.end()); }

void AudioMixer::init(int start_snapshot) {
    size_t params = 0;
    for (const Snapshot& s : snapshots) params = std::max(params, s.values.size());
    current_.assign(params, 0.0f);
    if (start_snapshot >= 0 && size_t(start_snapshot) < snapshots.size()) current_ = snapshots[start_snapshot].values;
    overridden_.assign(params, 0);
    override_.assign(params, 0.0f);
    curves_.assign(params, uint8_t(TransitionCurve::Linear));
    dirty_ = true;
}

void AudioMixer::add_effect(uint32_t group, int type, bool bypass, const std::vector<uint32_t>& indices) {
    if (group >= groups.size() || bypass) return;
    Group& g = groups[group];
    if (g.bypass_effects) return;
    if (type == -2) {  // Attenuation
        g.post_fader = !g.reverbs.empty();
        return;
    }
    if (type != 17 || g.reverbs.size() >= Mixer::kMaxBusEffects || indices.size() != SfxReverb::kParameters) return;
    for (uint32_t i : indices)
        if (i >= parameter_count()) return;
    auto& fx = g.reverbs.emplace_back();
    std::copy(indices.begin(), indices.end(), fx.indices.begin());
}

float AudioMixer::value(uint32_t index) const {
    if (index >= current_.size()) return 0.0f;
    return overridden_[index] ? override_[index] : current_[index];
}

int AudioMixer::find_snapshot(const std::string& name) const {
    const uint32_t h = name_hash(name);
    for (size_t i = 0; i < snapshots.size(); i++)
        if (snapshots[i].name == name || (snapshots[i].name.empty() && snapshots[i].name_hash == h)) return int(i);
    return -1;
}

int AudioMixer::find_exposed(const std::string& name) const {
    const uint32_t h = name_hash(name);
    for (const auto& [hash, index] : exposed)
        if (hash == h) return int(index);
    return -1;
}

void AudioMixer::transition(const std::vector<std::pair<int, float>>& weighted, float seconds) {
    double total = 0;
    for (const auto& [i, w] : weighted)
        if (i >= 0 && size_t(i) < snapshots.size() && std::isfinite(w) && w > 0) total += w;
    if (total <= 0) return;
    std::vector<float> target(current_.size(), 0.0f);
    for (size_t p = 0; p < target.size(); p++) {
        double v = 0;
        for (const auto& [i, w] : weighted)
            if (i >= 0 && size_t(i) < snapshots.size() && std::isfinite(w) && w > 0)
                v += double(w) * double(snapshots[size_t(i)].values[p]);
        target[p] = float(v / total);
    }
    // A single snapshot's own transition curves; a blend moves linearly.
    if (weighted.size() == 1 && weighted[0].first >= 0 && size_t(weighted[0].first) < snapshots.size())
        curves_ = snapshots[size_t(weighted[0].first)].curves;
    else
        curves_.assign(current_.size(), uint8_t(TransitionCurve::Linear));
    from_ = current_;
    to_ = std::move(target);
    elapsed_ = 0;
    duration_ = std::isfinite(seconds) && seconds > 0 ? seconds : 0;
    transitioning_ = true;
    update(0);
}

bool AudioMixer::set_float(const std::string& name, float v) {
    const int i = find_exposed(name);
    if (i < 0) return false;
    overridden_[size_t(i)] = 1;
    override_[size_t(i)] = v;
    dirty_ = true;
    sync();
    return true;
}

bool AudioMixer::clear_float(const std::string& name) {
    const int i = find_exposed(name);
    if (i < 0) return false;
    overridden_[size_t(i)] = 0;
    dirty_ = true;
    sync();
    return true;
}

bool AudioMixer::get_float(const std::string& name, float& v) const {
    const int i = find_exposed(name);
    if (i < 0) return false;
    v = value(uint32_t(i));
    return true;
}

std::vector<int> AudioMixer::find_matching_groups(const std::string& sub_path) const {
    auto lower = [](std::string s) {
        for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
        return s;
    };
    const std::string want = lower(sub_path);
    std::vector<int> out;
    for (size_t i = 0; i < groups.size(); i++) {
        std::string path = groups[i].name;
        int guard = 0;
        for (int p = groups[i].parent; p >= 0 && guard < 64; p = groups[size_t(p)].parent, guard++)
            path = groups[size_t(p)].name + "/" + path;
        if (lower(path).find(want) != std::string::npos) out.push_back(int(i));
    }
    return out;
}

float AudioMixer::group_gain(int group) const {
    const Group& g = groups[size_t(group)];
    return g.mute ? 0.0f : db_to_gain(value(g.volume));
}

float AudioMixer::group_pitch(int group) const {
    const float p = value(groups[size_t(group)].pitch);
    return std::isfinite(p) && p > 0.0f ? std::clamp(p, 0.01f, 10.0f) : 1.0f;
}

float AudioMixer::audibility(int group) const {
    if (group < 0 || size_t(group) >= groups.size()) return 0.0f;
    float gain = 1.0f;
    int guard = 0;
    for (int g = group; g >= 0 && guard < 64; g = groups[size_t(g)].parent, guard++) gain *= group_gain(g);
    if (output_group_id) {
        if (auto* og = fast_object_cast<AudioMixerGroup>(find_object(output_group_id)); og && depth_ < kMaxDepth) {
            if (AudioMixer* m = og->mixer(); m && m != this) {
                depth_++;
                gain *= m->audibility(og->index());
                depth_--;
            }
        }
    }
    return gain;
}

int AudioMixer::parent_bus(int group) {
    const int p = groups[size_t(group)].parent;
    if (p >= 0) return bus_for(p);
    return output_group_id ? bus_for_group(output_group_id) : 0;
}

int AudioMixer::bus_for(int group) {
    if (group < 0 || size_t(group) >= groups.size()) return 0;
    if (groups[size_t(group)].bus) return groups[size_t(group)].bus;
    Mixer* mx = audio::mixer();
    if (!mx || depth_ >= kMaxDepth) return 0;
    depth_++;
    const int parent = parent_bus(group);
    depth_--;
    const int id = allocate_bus(mx);
    if (!id) {
        RWARN_ONCE("audio", "AudioMixer '%s': no bus left for group '%s' (and maybe others): it plays through its parent",
                   name.c_str(), groups[size_t(group)].name.c_str());
        return parent;
    }
    Group& g = groups[size_t(group)];
    g.bus = id;
    set_group_bus(*mx, g, parent, group_gain(group));
    g.sent_pitch = group_pitch(group);
    mx->set_bus_pitch(id, g.sent_pitch);
    sync_reverbs(*mx, *this, g, true);
    return id;
}

void AudioMixer::update(float dt) {
    if (transitioning_) {
        if (std::isfinite(dt) && dt > 0) elapsed_ += dt;
        const float t = duration_ > 0 ? std::min(1.0f, elapsed_ / duration_) : 1.0f;
        for (size_t p = 0; p < current_.size() && p < from_.size() && p < to_.size(); p++) {
            const auto c = p < curves_.size() ? TransitionCurve(curves_[p]) : TransitionCurve::Linear;
            current_[p] = from_[p] + (to_[p] - from_[p]) * curve(c, t);
        }
        if (t >= 1.0f) transitioning_ = false;
        dirty_ = true;
    }
    sync();
    // Several exposed controls can change in one frame. Send at most one complete chain edit per bus.
    if (effects_dirty_) {
        effects_dirty_ = false;
        if (Mixer* mx = audio::mixer())
            for (auto& g : groups)
                if (g.bus) sync_reverbs(*mx, *this, g, false);
    }
}

void AudioMixer::sync() {
    if (!dirty_) return;
    dirty_ = false;
    if (!audio::started()) return;  // no buses yet: bus_for gives them the values when it makes them
    Mixer* mx = audio::mixer();
    if (!mx) return;
    for (size_t i = 0; i < groups.size(); i++) {
        Group& g = groups[i];
        if (!g.bus) continue;
        if (!g.reverbs.empty()) effects_dirty_ = true;
        const int parent = parent_bus(int(i));
        const float gain = group_gain(int(i)), pitch = group_pitch(int(i));
        if (gain != g.sent_gain || parent != g.sent_parent) set_group_bus(*mx, g, parent, gain);
        if (pitch != g.sent_pitch) {
            mx->set_bus_pitch(g.bus, pitch);
            g.sent_pitch = pitch;
        }
    }
}

void AudioMixer::set_output_group(int32_t group_id) {
    if (group_id == output_group_id) return;
    output_group_id = group_id;
    dirty_ = true;
    for (Group& g : groups) g.sent_parent = -1;  // parents are sent again
    sync();
}

void update_mixers(float delta_time, float unscaled_delta_time) {
    for (size_t i = 0; i < g_mixers.size(); i++) {
        AudioMixer* m = g_mixers[i];
        m->update(m->update_mode == 1 ? unscaled_delta_time : delta_time);
    }
}

int bus_for_group(int32_t group_id) {
    if (!group_id) return 0;
    auto* g = fast_object_cast<AudioMixerGroup>(find_object(group_id));
    if (!g || g->destroyed) return 0;
    AudioMixer* m = g->mixer();
    return m ? m->bus_for(g->index()) : 0;
}

}  // namespace radical::audio

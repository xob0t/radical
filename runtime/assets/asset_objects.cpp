#include "assets/asset_objects.h"

#include <algorithm>
#include <cstddef>
#include <cstring>

#include "assets/assets.h"
#include "audio/audio.h"
#include "core/log.h"
#include "serialize/serialized_file.h"

namespace radical {

namespace {

namespace ser = serialize;
namespace u = serialize::unity;

// AudioClip as read here: the loader's binding plus m_Ambisonic, uncached (930 clips).
struct ClipData {
    std::string name;
    int32_t load_type = 0;
    int32_t channels = 0;
    int32_t frequency = 0;
    int32_t bits_per_sample = 0;
    float length = 0;
    bool preload_audio_data = true;
    bool load_in_background = false;
    bool ambisonic = false;
    u::StreamRef resource;
    int32_t compression_format = 0;
};
#define CF(path, kind, member) \
    ser::Field { path, ser::FieldKind::kind, static_cast<uint32_t>(offsetof(ClipData, member)) }
const ser::Field kClipFields[] = {
    CF("m_Name", String, name),
    CF("m_LoadType", I32, load_type),
    CF("m_Channels", I32, channels),
    CF("m_Frequency", I32, frequency),
    CF("m_BitsPerSample", I32, bits_per_sample),
    CF("m_Length", F32, length),
    CF("m_PreloadAudioData", Bool, preload_audio_data),
    CF("m_LoadInBackground", Bool, load_in_background),
    ser::Field{"m_Ambisonic", ser::FieldKind::Bool, static_cast<uint32_t>(offsetof(ClipData, ambisonic)), nullptr,
               nullptr, true},
    ser::Field{"m_Resource", ser::FieldKind::Struct, static_cast<uint32_t>(offsetof(ClipData, resource)),
               &u::StreamRef::kFields},
    CF("m_CompressionFormat", I32, compression_format),
};
#undef CF
const ser::FieldTable kClipTable = {"AudioClip (assets)", kClipFields, sizeof(kClipFields) / sizeof(kClipFields[0])};

// Large serialized TextAssets (> 64 KiB) keep only their file slice so multi-MB PNGs/data aren't pinned
// in the C heap forever. Reads only the first <= 512 bytes to parse m_Name and m_Script's offset/size.
bool try_load_lazy_text_asset(ser::ObjectHandle h, TextAsset*& out) {
    constexpr uint32_t kLazyThreshold = 64 * 1024;
    if (!h.file || !h.info || h.info->size <= kLazyThreshold) return false;
    const ser::TypeLayout& l = h.file->layout(*h.info);
    if (!l.tree || l.tree->nodes.empty()) return false;
    const uint32_t c0 = l.tree->first_child(0);
    if (c0 == ser::kNoNode || std::strcmp(l.tree->name(c0), "m_Name") != 0 || l.tree->nodes[c0].prim != ser::Prim::String)
        return false;
    const uint32_t c1 = l.tree->next_sibling(0, c0);
    if (c1 == ser::kNoNode || std::strcmp(l.tree->name(c1), "m_Script") != 0) return false;
    const ser::Prim p1 = l.tree->nodes[c1].prim;
    if (p1 != ser::Prim::String && p1 != ser::Prim::TypelessData) return false;

    uint8_t head[512];
    const size_t head_len = std::min<size_t>(h.info->size, sizeof head);
    if (!h.file->read_range(h.info->offset, head, head_len)) return false;
    ser::ByteReader r(head, head_len, h.file->big_endian());
    std::string name;
    if (!r.aligned_string(name)) return false;
    const int32_t script_len = r.i32();
    if (!r.ok() || script_len < 0) return false;
    const uint64_t rel_off = r.pos();
    if (rel_off + uint64_t(script_len) > h.info->size) return false;

    auto* t = new TextAsset();
    t->name = std::move(name);
    t->lazy_file = h.file;
    t->lazy_offset = h.info->offset + rel_off;
    t->lazy_size = uint32_t(script_len);
    out = t;
    return true;
}

Object* load_text_asset(ser::ObjectHandle h) {
    TextAsset* lazy = nullptr;
    if (try_load_lazy_text_asset(h, lazy)) return lazy;
    u::TextAsset data;
    if (!assets::db().load_into(h, u::TextAsset::kFields, &data)) return nullptr;
    auto* t = new TextAsset();
    t->name = std::move(data.name);
    t->bytes = std::move(data.bytes);
    return t;
}

Object* load_audio_clip(ser::ObjectHandle h) {
    ClipData d;
    if (!assets::db().load_into(h, kClipTable, &d)) return nullptr;
    auto* c = new AudioClip();
    c->name = std::move(d.name);
    c->load_type = d.load_type;
    c->channels = d.channels;
    c->frequency = d.frequency;
    c->bits_per_sample = d.bits_per_sample;
    c->length = d.length;
    c->preload_audio_data = d.preload_audio_data;
    c->load_in_background = d.load_in_background;
    c->ambisonic = d.ambisonic;
    c->resource = d.resource;
    c->compression_format = d.compression_format;
    audio::clip_loaded(c);  // preloadAudioData: the clip's data loads with it
    return c;
}

// AnimationClip (74): timing and flags.
struct AnimClipData {
    std::string name;
    bool legacy = false;
    float sample_rate = 60.0f;
    float start_time = 0.0f;
    float stop_time = 0.0f;
    bool loop_time = false;
};
const ser::Field kAnimClipFields[] = {
    {"m_Name", ser::FieldKind::String, static_cast<uint32_t>(offsetof(AnimClipData, name))},
    {"m_Legacy", ser::FieldKind::Bool, static_cast<uint32_t>(offsetof(AnimClipData, legacy)), nullptr, nullptr, true},
    {"m_SampleRate", ser::FieldKind::F32, static_cast<uint32_t>(offsetof(AnimClipData, sample_rate)), nullptr, nullptr,
     true},
    {"m_MuscleClip.m_StartTime", ser::FieldKind::F32, static_cast<uint32_t>(offsetof(AnimClipData, start_time)),
     nullptr, nullptr, true},
    {"m_MuscleClip.m_StopTime", ser::FieldKind::F32, static_cast<uint32_t>(offsetof(AnimClipData, stop_time)), nullptr,
     nullptr, true},
    {"m_MuscleClip.m_LoopTime", ser::FieldKind::Bool, static_cast<uint32_t>(offsetof(AnimClipData, loop_time)), nullptr,
     nullptr, true},
};
const ser::FieldTable kAnimClipTable = {"AnimationClip", kAnimClipFields,
                                        sizeof(kAnimClipFields) / sizeof(kAnimClipFields[0])};

Object* load_animation_clip(ser::ObjectHandle h) {
    AnimClipData d;
    if (!assets::db().load_into(h, kAnimClipTable, &d)) return nullptr;
    auto* c = new AnimationClip();
    c->name = std::move(d.name);
    c->legacy = d.legacy;
    c->sample_rate = d.sample_rate > 0.0f ? d.sample_rate : 60.0f;
    c->length = std::max(0.0f, d.stop_time - d.start_time);
    c->loop_time = d.loop_time;
    return c;
}

// AnimatorController (91): layers, state machines, states, and clip PPtrs.
struct BlendNodeData {
    uint32_t clip_id = 0xffffffffu;
};
const ser::Field kBlendNodeFields[] = {
    {"data.m_ClipID", ser::FieldKind::U32, static_cast<uint32_t>(offsetof(BlendNodeData, clip_id)), nullptr, nullptr,
     true},
};
const ser::FieldTable kBlendNodeTable = {"BlendTreeNodeConstant", kBlendNodeFields, 1};
const ser::ArrayOps kBlendNodeVec = {&kBlendNodeTable, ser::vec_resize<std::vector<BlendNodeData>>,
                                     ser::vec_at<std::vector<BlendNodeData>>};

struct BlendTreeData {
    std::vector<BlendNodeData> nodes;
};
const ser::Field kBlendTreeFields[] = {
    {"data.m_NodeArray", ser::FieldKind::Array, static_cast<uint32_t>(offsetof(BlendTreeData, nodes)), nullptr,
     &kBlendNodeVec, true},
};
const ser::FieldTable kBlendTreeTable = {"BlendTreeConstant", kBlendTreeFields, 1};
const ser::ArrayOps kBlendTreeVec = {&kBlendTreeTable, ser::vec_resize<std::vector<BlendTreeData>>,
                                     ser::vec_at<std::vector<BlendTreeData>>};

struct StateConstData {
    std::vector<BlendTreeData> blend_trees;
    uint32_t name_id = 0;
    uint32_t path_id = 0;
    uint32_t full_path_id = 0;
    uint32_t tag_id = 0;
    float speed = 1.0f;
    bool loop = false;
};
const ser::Field kStateConstFields[] = {
    {"data.m_BlendTreeConstantArray", ser::FieldKind::Array,
     static_cast<uint32_t>(offsetof(StateConstData, blend_trees)), nullptr, &kBlendTreeVec, true},
    {"data.m_NameID", ser::FieldKind::U32, static_cast<uint32_t>(offsetof(StateConstData, name_id)), nullptr, nullptr,
     true},
    {"data.m_PathID", ser::FieldKind::U32, static_cast<uint32_t>(offsetof(StateConstData, path_id)), nullptr, nullptr,
     true},
    {"data.m_FullPathID", ser::FieldKind::U32, static_cast<uint32_t>(offsetof(StateConstData, full_path_id)), nullptr,
     nullptr, true},
    {"data.m_TagID", ser::FieldKind::U32, static_cast<uint32_t>(offsetof(StateConstData, tag_id)), nullptr, nullptr,
     true},
    {"data.m_Speed", ser::FieldKind::F32, static_cast<uint32_t>(offsetof(StateConstData, speed)), nullptr, nullptr,
     true},
    {"data.m_Loop", ser::FieldKind::Bool, static_cast<uint32_t>(offsetof(StateConstData, loop)), nullptr, nullptr,
     true},
};
const ser::FieldTable kStateConstTable = {"StateConstant", kStateConstFields,
                                          sizeof(kStateConstFields) / sizeof(kStateConstFields[0])};
const ser::ArrayOps kStateConstVec = {&kStateConstTable, ser::vec_resize<std::vector<StateConstData>>,
                                      ser::vec_at<std::vector<StateConstData>>};

struct StateMachineData {
    std::vector<StateConstData> states;
    uint32_t default_state = 0;
};
const ser::Field kStateMachineFields[] = {
    {"data.m_StateConstantArray", ser::FieldKind::Array, static_cast<uint32_t>(offsetof(StateMachineData, states)),
     nullptr, &kStateConstVec, true},
    {"data.m_DefaultState", ser::FieldKind::U32, static_cast<uint32_t>(offsetof(StateMachineData, default_state)),
     nullptr, nullptr, true},
};
const ser::FieldTable kStateMachineTable = {"StateMachineConstant", kStateMachineFields, 2};
const ser::ArrayOps kStateMachineVec = {&kStateMachineTable, ser::vec_resize<std::vector<StateMachineData>>,
                                        ser::vec_at<std::vector<StateMachineData>>};

struct LayerConstData {
    uint32_t state_machine_index = 0;
};
const ser::Field kLayerConstFields[] = {
    {"data.m_StateMachineIndex", ser::FieldKind::U32,
     static_cast<uint32_t>(offsetof(LayerConstData, state_machine_index)), nullptr, nullptr, true},
};
const ser::FieldTable kLayerConstTable = {"LayerConstant", kLayerConstFields, 1};
const ser::ArrayOps kLayerConstVec = {&kLayerConstTable, ser::vec_resize<std::vector<LayerConstData>>,
                                      ser::vec_at<std::vector<LayerConstData>>};

const ser::Field kPPtrElemFields[] = {{"", ser::FieldKind::Struct, 0, &u::PPtr::kFields}};
const ser::FieldTable kPPtrElemTable = {"PPtr", kPPtrElemFields, 1};
const ser::ArrayOps kPPtrVecOps = {&kPPtrElemTable, ser::vec_resize<std::vector<u::PPtr>>,
                                   ser::vec_at<std::vector<u::PPtr>>};

struct AnimCtrlData {
    std::string name;
    std::vector<LayerConstData> layers;
    std::vector<StateMachineData> state_machines;
    std::vector<u::PPtr> clips;
};
const ser::Field kAnimCtrlFields[] = {
    {"m_Name", ser::FieldKind::String, static_cast<uint32_t>(offsetof(AnimCtrlData, name))},
    {"m_Controller.m_LayerArray", ser::FieldKind::Array, static_cast<uint32_t>(offsetof(AnimCtrlData, layers)), nullptr,
     &kLayerConstVec, true},
    {"m_Controller.m_StateMachineArray", ser::FieldKind::Array,
     static_cast<uint32_t>(offsetof(AnimCtrlData, state_machines)), nullptr, &kStateMachineVec, true},
    {"m_AnimationClips", ser::FieldKind::Array, static_cast<uint32_t>(offsetof(AnimCtrlData, clips)), nullptr,
     &kPPtrVecOps, true},
};
const ser::FieldTable kAnimCtrlTable = {"AnimatorController", kAnimCtrlFields,
                                        sizeof(kAnimCtrlFields) / sizeof(kAnimCtrlFields[0])};

Object* load_animator_controller(ser::ObjectHandle h) {
    AnimCtrlData d;
    if (!assets::db().load_into(h, kAnimCtrlTable, &d)) return nullptr;
    auto* ctrl = new RuntimeAnimatorController(ClassID::AnimatorController);
    ctrl->name = std::move(d.name);
    assets::adopt(h, ctrl);
    ctrl->clips.reserve(d.clips.size());
    for (const u::PPtr& p : d.clips) ctrl->clips.push_back(dynamic_cast<AnimationClip*>(assets::load(h.file, p)));
    ctrl->layers.reserve(d.layers.size());
    for (const LayerConstData& l : d.layers) {
        RuntimeAnimatorController::Layer layer;
        layer.state_machine_index = l.state_machine_index;
        if (l.state_machine_index < d.state_machines.size()) {
            const StateMachineData& sm = d.state_machines[l.state_machine_index];
            layer.default_state_index = sm.default_state;
            layer.states.reserve(sm.states.size());
            for (const StateConstData& s : sm.states) {
                RuntimeAnimatorController::State st;
                st.name_hash = s.name_id;
                st.path_hash = s.path_id;
                st.full_path_hash = s.full_path_id;
                st.tag_hash = s.tag_id;
                st.speed = s.speed;
                st.loop = s.loop;
                if (!s.blend_trees.empty() && !s.blend_trees[0].nodes.empty())
                    st.clip_index = s.blend_trees[0].nodes[0].clip_id;
                layer.states.push_back(st);
            }
        }
        ctrl->layers.push_back(std::move(layer));
    }
    return ctrl;
}

// AnimatorOverrideController (221).
struct AnimClipOverrideData {
    u::PPtr original_clip;
    u::PPtr override_clip;
};
const ser::Field kAnimClipOverrideFields[] = {
    {"m_OriginalClip", ser::FieldKind::Struct, static_cast<uint32_t>(offsetof(AnimClipOverrideData, original_clip)),
     &u::PPtr::kFields},
    {"m_OverrideClip", ser::FieldKind::Struct, static_cast<uint32_t>(offsetof(AnimClipOverrideData, override_clip)),
     &u::PPtr::kFields},
};
const ser::FieldTable kAnimClipOverrideTable = {"AnimationClipOverride", kAnimClipOverrideFields, 2};
const ser::ArrayOps kAnimClipOverrideVec = {&kAnimClipOverrideTable,
                                            ser::vec_resize<std::vector<AnimClipOverrideData>>,
                                            ser::vec_at<std::vector<AnimClipOverrideData>>};

struct AnimOverrideCtrlData {
    std::string name;
    u::PPtr controller;
    std::vector<AnimClipOverrideData> clips;
};
const ser::Field kAnimOverrideCtrlFields[] = {
    {"m_Name", ser::FieldKind::String, static_cast<uint32_t>(offsetof(AnimOverrideCtrlData, name))},
    {"m_Controller", ser::FieldKind::Struct, static_cast<uint32_t>(offsetof(AnimOverrideCtrlData, controller)),
     &u::PPtr::kFields, nullptr, true},
    {"m_Clips", ser::FieldKind::Array, static_cast<uint32_t>(offsetof(AnimOverrideCtrlData, clips)), nullptr,
     &kAnimClipOverrideVec, true},
};
const ser::FieldTable kAnimOverrideCtrlTable = {"AnimatorOverrideController", kAnimOverrideCtrlFields, 3};

Object* load_animator_override_controller(ser::ObjectHandle h) {
    AnimOverrideCtrlData d;
    if (!assets::db().load_into(h, kAnimOverrideCtrlTable, &d)) return nullptr;
    auto* ctrl = new RuntimeAnimatorController(ClassID::AnimatorOverrideController);
    ctrl->name = std::move(d.name);
    assets::adopt(h, ctrl);
    ctrl->base_controller = dynamic_cast<RuntimeAnimatorController*>(assets::load(h.file, d.controller));
    ctrl->overrides.reserve(d.clips.size());
    for (const auto& ov : d.clips) {
        auto* orig = dynamic_cast<AnimationClip*>(assets::load(h.file, ov.original_clip));
        auto* repl = dynamic_cast<AnimationClip*>(assets::load(h.file, ov.override_clip));
        if (orig && repl) ctrl->overrides.push_back({orig, repl});
    }
    return ctrl;
}

const bool g_registered = (assets::register_factory(ClassID::TextAsset, load_text_asset),
                           assets::register_factory(ClassID::AudioClip, load_audio_clip),
                           assets::register_factory(ClassID::AnimationClip, load_animation_clip),
                           assets::register_factory(ClassID::AnimatorController, load_animator_controller),
                           assets::register_factory(ClassID::AnimatorOverrideController, load_animator_override_controller),
                           true);

uint32_t le32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }

}  // namespace

bool TextAsset::read_bytes(void* dst, size_t max_len) const {
    const size_t n = byte_size();
    if (max_len < n) return false;
    if (n == 0) return true;
    if (lazy_file) return lazy_file->read_range(lazy_offset, dst, n);
    std::memcpy(dst, bytes.data(), n);
    return true;
}

bool TextAsset::read_slice(uint64_t rel_offset, void* dst, size_t len) const {
    const size_t n = byte_size();
    if (rel_offset > n || len > n - rel_offset) return false;
    if (len == 0) return true;
    if (lazy_file) return lazy_file->read_range(lazy_offset + rel_offset, dst, len);
    std::memcpy(dst, bytes.data() + rel_offset, len);
    return true;
}

void AudioClip::on_retire() { audio::clip_gone(this); }

AudioClip::~AudioClip() {
    begin_destroy();
    if (!retired_) audio::clip_gone(this);
}

int64_t AudioClip::samples() {
    if (samples_ != -2) return samples_;
    samples_ = -1;
    // FSB5: "FSB5", version, subsong count, sample header size, ... then per subsong a 64-bit
    // packed header whose bits 34..63 are the sample count (vgmstream's fsb5.c layout).
    u::StreamRef head = resource;
    if (head.size > 0x48) head.size = 0x48;
    std::vector<uint8_t> b;
    if (!assets::db().read_stream(head, b) || b.size() < 0x48 || std::memcmp(b.data(), "FSB5", 4) != 0) {
        RWARN("assets", "AudioClip %s: no FSB5 header in %s; samples unknown", name.c_str(), resource.path.c_str());
        return samples_;
    }
    uint32_t version = le32(&b[4]);
    size_t base = version == 0 ? 0x40 : 0x3c;
    uint64_t mode = uint64_t(le32(&b[base])) | uint64_t(le32(&b[base + 4])) << 32;
    samples_ = int64_t((mode >> 34) & 0x3fffffffu);
    return samples_;
}

}  // namespace radical

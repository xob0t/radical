// UnityEngine.Playables (PlayableGraph / PlayableHandle / PlayableOutputHandle),
// UnityEngine.Animations.*Playable*, and UnityEngine.Audio.*Playable* bindings for Unity 6 and Unity 2020.
//
// Radical plays a PlayableDirector's timeline itself (player/director.cpp), while also allowing Unity.Timeline and
// game scripts to build playable graphs (nodes, inputs, weights, script instances, animation/audio playables, outputs,
// and notification receivers) on a PlayableDirector graph or a standalone PlayableGraph.Create() graph.
//
// Handle encoding (32-bit and 64-bit safe, never collides with Object::instance_id):
// - A PlayableDirector's graph and root playable use {intptr_t(pd->instance_id), pd->graph_version}.
// - Standalone PlayableGraph.Create() graphs use {kStandaloneGraphBase + slot, graph.version}.
// - Created PlayableHandle nodes use {kNodeHandleBase + slot, node.version}.
// - Created PlayableOutputHandle outputs use {kOutputHandleBase + slot, output.version}.
// All structs are {IntPtr m_Handle; UInt32 m_Version}; both Unity 6 instance icalls and Unity 2020 static
// *_Injected(ref Handle, ...) icalls receive the struct's address as their first argument.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "animation/objects.h"
#include "assets/asset_objects.h"
#include "audio/audio.h"
#include "bindings/playables.h"
#include "core/log.h"
#include "core/math.h"
#include "core/object.h"
#include "player/director.h"
#include "player/player.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"

using namespace radical;
using player::PlayableGraphHandle;

namespace {

// UnityEngine.Playables.PlayableGraph, PlayableHandle, and PlayableOutputHandle.
struct ManagedHandle {
    intptr_t handle = 0;
    uint32_t version = 0;

    bool operator==(const ManagedHandle& o) const { return handle == o.handle && version == o.version; }
    bool operator!=(const ManagedHandle& o) const { return !(*this == o); }
};
static_assert(sizeof(ManagedHandle) == sizeof(void*) * 2, "PlayableGraph/PlayableHandle: IntPtr + UInt32");

// UnityEngine.Playables.FrameRate: single int32 m_Rate field.
struct ManagedFrameRate {
    int32_t rate = 0;
};
static_assert(sizeof(ManagedFrameRate) == sizeof(int32_t), "Playables.FrameRate: Int32 m_Rate");

// Handle spaces disjoint from Object::instance_id on both 32-bit (Vita) and 64-bit (PC).
constexpr intptr_t kStandaloneGraphBase = intptr_t(0x20000000);
constexpr intptr_t kStandaloneGraphLimit = intptr_t(0x3fffffff);
constexpr intptr_t kNodeHandleBase = intptr_t(0x40000000);
constexpr intptr_t kNodeHandleLimit = intptr_t(0x5fffffff);
constexpr intptr_t kOutputHandleBase = intptr_t(0x60000000);
constexpr intptr_t kOutputHandleLimit = intptr_t(0x7fffffff);

struct GraphKey {
    intptr_t handle = 0;
    uint32_t version = 0;

    bool operator==(const GraphKey& o) const { return handle == o.handle && version == o.version; }
};

struct GraphKeyHash {
    size_t operator()(const GraphKey& k) const noexcept {
        return std::hash<intptr_t>{}(k.handle) ^ (std::hash<uint32_t>{}(k.version) * 2654435761u);
    }
};

// Holds a managed object reference via GC handle when IL2CPP GC handles are installed, or a raw pointer in
// lightweight unit tests without a managed runtime.
struct ManagedRef {
    Il2CppGCHandle gc_handle = nullptr;
    Il2CppObject* raw = nullptr;

    ManagedRef() = default;
    ~ManagedRef() { reset(); }
    ManagedRef(const ManagedRef&) = delete;
    ManagedRef& operator=(const ManagedRef&) = delete;
    ManagedRef(ManagedRef&& o) noexcept : gc_handle(o.gc_handle), raw(o.raw) {
        o.gc_handle = nullptr;
        o.raw = nullptr;
    }
    ManagedRef& operator=(ManagedRef&& o) noexcept {
        if (this != &o) {
            reset();
            gc_handle = o.gc_handle;
            raw = o.raw;
            o.gc_handle = nullptr;
            o.raw = nullptr;
        }
        return *this;
    }

    void set(Il2CppObject* obj) {
        reset();
        if (!obj) return;
        if (il2cpp::il2cpp_gchandle_new && il2cpp::il2cpp_gchandle_get_target && il2cpp::il2cpp_gchandle_free) {
            gc_handle = il2cpp::il2cpp_gchandle_new(obj, false);
        } else {
            raw = obj;
        }
    }

    Il2CppObject* get() const {
        if (gc_handle && il2cpp::il2cpp_gchandle_get_target) return il2cpp::il2cpp_gchandle_get_target(gc_handle);
        return raw;
    }

    void reset() {
        if (gc_handle && il2cpp::il2cpp_gchandle_free) il2cpp::il2cpp_gchandle_free(gc_handle);
        gc_handle = nullptr;
        raw = nullptr;
    }
};

struct InputPort {
    ManagedHandle source{};
    int32_t source_output_port = 0;
    float weight = 1.0f;
};

struct OutputPort {
    ManagedHandle destination{};
    int32_t destination_input_port = 0;
};

enum class NodeKind : uint8_t {
    Generic = 0,
    AnimationClip,
    AnimationMixer,
    AnimationLayerMixer,
    AnimationMotionXToDelta,
    AnimationOffset,
    AnimationRemoveScale,
    AudioClip,
    AudioMixer,
};

enum class OutputKind : uint8_t {
    Script = 0,
    Animation,
    Audio,
};

std::shared_ptr<audio::Source> make_playable_audio_voice() {
    return std::shared_ptr<audio::Source>(new audio::Source(), [](audio::Source* s) {
        if (!s) return;
        if (s->active && audio::started()) {
            if (audio::Mixer* m = audio::mixer()) m->stop(*s);
        }
        delete s;
    });
}

struct PlayableNode {
    bool alive = false;
    GraphKey graph{};
    uint32_t version = 0;
    NodeKind kind = NodeKind::Generic;
    double time = 0.0;
    double previous_time = 0.0;
    double duration = std::numeric_limits<double>::infinity();
    double speed = 1.0;
    int32_t play_state = 1;  // 0 Paused, 1 Playing
    int32_t wrap_mode = 0;   // 0 Hold, 1 Loop, 2 None
    int32_t traversal_mode = 0;
    bool done = false;
    bool done_cleared = false;
    bool propagate_set_time = true;

    // Animation playable properties.
    int32_t clip_id = 0;
    int32_t animated_properties_clip_id = 0;
    bool normalize_weights = false;
    bool single_layer_optimization = true;
    bool apply_foot_ik = false;
    bool loop_time = false;
    bool override_loop_time = false;
    bool remove_start_offset = true;
    bool absolute_motion = false;
    Vector3 offset_pos{0, 0, 0};
    Quaternion offset_rot{0, 0, 0, 1};
    std::vector<int32_t> layer_masks;

    // Audio playable properties.
    bool audio_looped = false;
    bool audio_normalize_volumes = false;
    float audio_volume = 1.0f;
    float audio_stereo_pan = 0.0f;
    float audio_spatial_blend = 0.0f;
    double audio_start_delay = 0.0;
    double audio_pause_delay = 0.0;
    bool audio_voice_playing = false;
    bool audio_seek_dirty = false;
    std::shared_ptr<audio::Source> audio_voice;

    std::vector<InputPort> inputs;
    std::vector<OutputPort> outputs;
    ManagedRef script_instance;
};

struct PlayableOutput {
    bool alive = false;
    GraphKey graph{};
    uint32_t version = 0;
    OutputKind kind = OutputKind::Script;
    std::string name;
    ManagedHandle source_playable{};
    int32_t source_output_port = 0;
    float weight = 1.0f;
    int32_t reference_object_id = 0;
    int32_t user_data_id = 0;
    int32_t target_animator_id = 0;
    int32_t target_audio_source_id = 0;
    bool evaluate_on_seek = true;
    std::vector<ManagedRef> receivers;
};

struct StandaloneGraph {
    bool alive = false;
    uint32_t version = 0;
    std::string name;
    bool playing = false;
    int32_t update_mode = 1;
};

struct GraphState {
    std::vector<uint32_t> node_slots;
    std::vector<uint32_t> output_slots;
    std::vector<InputPort> root_inputs;
    bool match_frame_rate = false;
    int32_t frame_rate = 0;
    ManagedRef custom_resolver;
};

struct PlayableRegistry {
    std::vector<StandaloneGraph> standalone_graphs;
    std::vector<uint32_t> free_standalone_graphs;
    std::vector<PlayableNode> nodes;
    std::vector<uint32_t> free_nodes;
    std::vector<PlayableOutput> outputs;
    std::vector<uint32_t> free_outputs;
    std::unordered_map<GraphKey, GraphState, GraphKeyHash> graphs;
    uint32_t next_version = 1;
};

PlayableRegistry& registry() {
    static PlayableRegistry r;
    return r;
}

bool is_standalone_graph_handle(const ManagedHandle* h) {
    return h && h->handle >= kStandaloneGraphBase && h->handle <= kStandaloneGraphLimit;
}

bool is_node_handle(const ManagedHandle* h) {
    return h && h->handle >= kNodeHandleBase && h->handle <= kNodeHandleLimit;
}

bool is_output_handle(const ManagedHandle* h) {
    return h && h->handle >= kOutputHandleBase && h->handle <= kOutputHandleLimit;
}

StandaloneGraph* standalone_graph_of(const GraphKey& key) {
    if (key.handle < kStandaloneGraphBase || key.handle > kStandaloneGraphLimit) return nullptr;
    auto& r = registry();
    const size_t slot = size_t(key.handle - kStandaloneGraphBase);
    if (slot >= r.standalone_graphs.size()) return nullptr;
    StandaloneGraph& g = r.standalone_graphs[slot];
    if (!g.alive || g.version != key.version) return nullptr;
    return &g;
}

StandaloneGraph* standalone_graph_of(const ManagedHandle* h) {
    return h ? standalone_graph_of(GraphKey{h->handle, h->version}) : nullptr;
}

bool graph_live(const GraphKey& key) {
    if (!key.handle) return false;
    if (standalone_graph_of(key)) return true;
    return player::director_of_graph(PlayableGraphHandle{key.handle, key.version}) != nullptr;
}

void stop_node_audio_voice(PlayableNode& n) {
    if (n.audio_voice && n.audio_voice->active && audio::started()) {
        if (audio::Mixer* m = audio::mixer()) m->stop(*n.audio_voice);
    }
    n.audio_voice_playing = false;
    n.audio_seek_dirty = false;
}

void stop_graph_audio(const GraphKey& gkey) {
    auto& r = registry();
    auto it = r.graphs.find(gkey);
    if (it == r.graphs.end()) return;
    for (uint32_t slot : it->second.node_slots) {
        if (slot < r.nodes.size() && r.nodes[slot].alive) stop_node_audio_voice(r.nodes[slot]);
    }
}

void sanitize_audio_bus(int& bus_id, float& input_scale) {
    if (bus_id < 0 || bus_id >= audio::Mixer::kMaxBuses) bus_id = 0;
    if (!std::isfinite(input_scale) || input_scale < 0.0f) input_scale = 0.0f;
}

void release_node_slot(PlayableRegistry& r, uint32_t slot) {
    if (slot >= r.nodes.size() || !r.nodes[slot].alive) return;
    stop_node_audio_voice(r.nodes[slot]);
    r.nodes[slot].audio_voice.reset();
    r.nodes[slot].alive = false;
    r.nodes[slot].script_instance.reset();
    r.nodes[slot].inputs.clear();
    r.nodes[slot].outputs.clear();
    r.nodes[slot].layer_masks.clear();
    r.free_nodes.push_back(slot);
}

void release_output_slot(PlayableRegistry& r, uint32_t slot) {
    if (slot >= r.outputs.size() || !r.outputs[slot].alive) return;
    r.outputs[slot].alive = false;
    r.outputs[slot].receivers.clear();
    r.outputs[slot].name.clear();
    r.free_outputs.push_back(slot);
}

// Reclaims nodes/outputs whose owning PlayableDirector graph has stopped or been destroyed.
void prune_stale_graphs() {
    auto& r = registry();
    for (auto it = r.graphs.begin(); it != r.graphs.end();) {
        if (!graph_live(it->first)) {
            for (uint32_t slot : it->second.node_slots) release_node_slot(r, slot);
            for (uint32_t slot : it->second.output_slots) release_output_slot(r, slot);
            it = r.graphs.erase(it);
        } else {
            ++it;
        }
    }
}

void once(const std::string& what) {
    RWARN_ONCE_KEY("playables", what.c_str(), "%s", what.c_str());
}

PlayableDirector* director_of(const ManagedHandle* h, const char* api) {
    if (!h) return nullptr;
    if (is_standalone_graph_handle(h)) return nullptr;
    PlayableDirector* pd = player::director_of_graph(PlayableGraphHandle{h->handle, h->version});
    if (!pd && h->handle) once(std::string(api) + " on a stopped or destroyed graph: Unity throws; ignored");
    return pd;
}

PlayableNode* node_of(const ManagedHandle* h) {
    if (!is_node_handle(h)) return nullptr;
    auto& r = registry();
    const size_t slot = size_t(h->handle - kNodeHandleBase);
    if (slot >= r.nodes.size()) return nullptr;
    PlayableNode& n = r.nodes[slot];
    if (!n.alive || n.version != h->version || !graph_live(n.graph)) return nullptr;
    return &n;
}

PlayableOutput* output_of(const ManagedHandle* h) {
    if (!is_output_handle(h)) return nullptr;
    auto& r = registry();
    const size_t slot = size_t(h->handle - kOutputHandleBase);
    if (slot >= r.outputs.size()) return nullptr;
    PlayableOutput& o = r.outputs[slot];
    if (!o.alive || o.version != h->version || !graph_live(o.graph)) return nullptr;
    return &o;
}

bool handle_belongs_to_graph(const ManagedHandle* h, const GraphKey& key) {
    if (!h || !h->handle) return false;
    if (h->handle == key.handle && h->version == key.version) return graph_live(key);
    if (PlayableNode* n = node_of(h)) return n->graph == key;
    return false;
}

std::vector<InputPort>* inputs_of(const ManagedHandle* h) {
    if (PlayableNode* n = node_of(h)) return &n->inputs;
    if (h && !is_standalone_graph_handle(h) && graph_live({h->handle, h->version}))
        return &registry().graphs[{h->handle, h->version}].root_inputs;
    return nullptr;
}

const std::vector<InputPort>* inputs_of_const(const ManagedHandle* h) {
    if (PlayableNode* n = node_of(h)) return &n->inputs;
    if (h && !is_standalone_graph_handle(h) && graph_live({h->handle, h->version})) {
        auto& r = registry();
        auto it = r.graphs.find({h->handle, h->version});
        return it != r.graphs.end() ? &it->second.root_inputs : nullptr;
    }
    return nullptr;
}

void store(ManagedHandle* out, const PlayableGraphHandle& g) {
    if (out) *out = {g.handle, g.version};
}

void clear_handle(ManagedHandle* out) {
    if (out) *out = {0, 0};
}

void create_standalone_graph(std::string name, ManagedHandle* out) {
    clear_handle(out);
    prune_stale_graphs();
    auto& r = registry();
    uint32_t slot = 0;
    if (!r.free_standalone_graphs.empty()) {
        slot = r.free_standalone_graphs.back();
        r.free_standalone_graphs.pop_back();
    } else {
        slot = uint32_t(r.standalone_graphs.size());
        r.standalone_graphs.emplace_back();
    }
    const uint32_t ver = r.next_version++;
    if (r.next_version == 0) r.next_version = 1;
    StandaloneGraph& g = r.standalone_graphs[slot];
    g = StandaloneGraph{};
    g.alive = true;
    g.version = ver;
    g.name = std::move(name);
    const GraphKey key{kStandaloneGraphBase + intptr_t(slot), ver};
    r.graphs[key] = GraphState{};
    if (out) *out = {key.handle, key.version};
}

bool create_node(const ManagedHandle* graph, NodeKind kind, ManagedHandle* out, PlayableNode** out_node = nullptr) {
    clear_handle(out);
    if (!graph || !graph_live({graph->handle, graph->version})) return false;
    prune_stale_graphs();
    auto& r = registry();
    uint32_t slot = 0;
    if (!r.free_nodes.empty()) {
        slot = r.free_nodes.back();
        r.free_nodes.pop_back();
    } else {
        slot = uint32_t(r.nodes.size());
        r.nodes.emplace_back();
    }
    const uint32_t ver = r.next_version++;
    if (r.next_version == 0) r.next_version = 1;
    PlayableNode& n = r.nodes[slot];
    n = PlayableNode{};
    n.alive = true;
    n.graph = {graph->handle, graph->version};
    n.version = ver;
    n.kind = kind;
    n.outputs.resize(1);
    r.graphs[n.graph].node_slots.push_back(slot);
    if (out) *out = {kNodeHandleBase + intptr_t(slot), ver};
    if (out_node) *out_node = &n;
    return true;
}

bool create_output_utf8(const ManagedHandle* graph, OutputKind kind, std::string name, ManagedHandle* out) {
    clear_handle(out);
    if (!graph || !graph_live({graph->handle, graph->version})) return false;
    prune_stale_graphs();
    auto& r = registry();
    uint32_t slot = 0;
    if (!r.free_outputs.empty()) {
        slot = r.free_outputs.back();
        r.free_outputs.pop_back();
    } else {
        slot = uint32_t(r.outputs.size());
        r.outputs.emplace_back();
    }
    const uint32_t ver = r.next_version++;
    if (r.next_version == 0) r.next_version = 1;
    PlayableOutput& o = r.outputs[slot];
    o = PlayableOutput{};
    o.alive = true;
    o.graph = {graph->handle, graph->version};
    o.version = ver;
    o.kind = kind;
    o.name = std::move(name);
    r.graphs[o.graph].output_slots.push_back(slot);
    if (out) *out = {kOutputHandleBase + intptr_t(slot), ver};
    return true;
}

bool create_output(const ManagedHandle* graph, OutputKind kind, Il2CppString* name, ManagedHandle* out) {
    return create_output_utf8(graph, kind, managed::to_utf8(name), out);
}

bool create_output_span(const ManagedHandle* graph, OutputKind kind, managed::ManagedSpanWrapper* name,
                        ManagedHandle* out) {
    return create_output_utf8(graph, kind, managed::to_utf8(name), out);
}

Il2CppObject* reflection_type_of(Il2CppClass* klass) {
    if (!klass || !il2cpp::il2cpp_class_get_type || !il2cpp::il2cpp_type_get_object) return nullptr;
    const Il2CppType* t = il2cpp::il2cpp_class_get_type(klass);
    return t ? il2cpp::il2cpp_type_get_object(t) : nullptr;
}

bool root_done(const PlayableDirector* pd) {
    if (!pd) return false;
    if (pd->root_done) return true;
    if (pd->root_done_cleared) return false;
    return pd->duration > 0.0 && pd->wrap_mode != 1 && pd->time >= pd->duration;
}

bool node_done(const PlayableNode* n) {
    if (!n) return false;
    if (n->done) return true;
    if (n->done_cleared) return false;
    return std::isfinite(n->duration) && n->duration > 0.0 && n->wrap_mode != 1 && n->time >= n->duration;
}

void set_node_time_recursive(PlayableNode* n, double value, int depth) {
    if (!n || depth > 64) return;
    n->previous_time = n->time;
    n->time = value;
    n->done_cleared = false;
    n->audio_seek_dirty = true;
    if (!n->propagate_set_time) return;
    for (const InputPort& p : n->inputs) {
        if (PlayableNode* child = node_of(&p.source)) set_node_time_recursive(child, value, depth + 1);
    }
}

void disconnect_input_port(const ManagedHandle* dst_handle, int32_t dst_input_port) {
    auto* dst_inputs = inputs_of(dst_handle);
    if (!dst_inputs || dst_input_port < 0 || size_t(dst_input_port) >= dst_inputs->size()) return;
    InputPort& port = (*dst_inputs)[size_t(dst_input_port)];
    if (PlayableNode* src = node_of(&port.source)) {
        const size_t out_idx = size_t(port.source_output_port);
        if (port.source_output_port >= 0 && out_idx < src->outputs.size() &&
            src->outputs[out_idx].destination == *dst_handle &&
            src->outputs[out_idx].destination_input_port == dst_input_port) {
            src->outputs[out_idx] = OutputPort{};
        }
    }
    port.source = ManagedHandle{};
    port.source_output_port = 0;
}

void destroy_node_in_graph(const GraphKey& gkey, const ManagedHandle* handle, bool recursive, int depth = 0) {
    if (depth > 64) return;
    PlayableNode* n = node_of(handle);
    if (!n || !(n->graph == gkey)) return;
    if (recursive) {
        std::vector<ManagedHandle> children;
        children.reserve(n->inputs.size());
        for (const InputPort& p : n->inputs)
            if (p.source.handle) children.push_back(p.source);
        for (const ManagedHandle& child : children) destroy_node_in_graph(gkey, &child, true, depth + 1);
        n = node_of(handle);
        if (!n) return;
    }
    for (size_t i = 0; i < n->inputs.size(); ++i) disconnect_input_port(handle, int32_t(i));
    for (const OutputPort& op : n->outputs) {
        if (op.destination.handle) disconnect_input_port(&op.destination, op.destination_input_port);
    }
    auto& r = registry();
    const uint32_t slot = uint32_t(handle->handle - kNodeHandleBase);
    release_node_slot(r, slot);
    if (auto it = r.graphs.find(gkey); it != r.graphs.end()) {
        auto& slots = it->second.node_slots;
        slots.erase(std::remove(slots.begin(), slots.end(), slot), slots.end());
    }
}

void evaluate_audio_node(PlayableNode* n, float weight, double dt, bool graph_playing,
                         audio::AudioSourceComponent* target, int depth) {
    if (!n || depth > 64) return;
    const bool node_active = graph_playing && n->play_state == 1 && !node_done(n);

    if (n->kind == NodeKind::AudioMixer) {
        float weight_sum = 0.0f;
        if (n->audio_normalize_volumes) {
            for (const InputPort& p : n->inputs) {
                if (p.source.handle && p.weight > 0.0f) weight_sum += p.weight;
            }
        }
        const float norm = (n->audio_normalize_volumes && weight_sum > 1.0f) ? (1.0f / weight_sum) : 1.0f;
        for (const InputPort& p : n->inputs) {
            if (PlayableNode* child = node_of(&p.source)) {
                evaluate_audio_node(child, weight * std::max(0.0f, p.weight) * norm, dt, node_active, target,
                                    depth + 1);
            }
        }
        return;
    }

    if (n->kind == NodeKind::AudioClip) {
        const double raw_step = std::max(0.0, dt);
        if (node_active && raw_step > 0.0) {
            double step = raw_step;
            bool pause_triggered = false;
            if (n->audio_pause_delay > 0.0 && std::isfinite(n->audio_pause_delay)) {
                if (step >= n->audio_pause_delay) {
                    step = n->audio_pause_delay;
                    n->audio_pause_delay = 0.0;
                    pause_triggered = true;
                } else {
                    n->audio_pause_delay -= step;
                }
            }
            if (n->audio_start_delay > 0.0) {
                if (step >= n->audio_start_delay) {
                    const double rem = step - n->audio_start_delay;
                    n->audio_start_delay = 0.0;
                    n->previous_time = n->time;
                    n->time += rem * n->speed;
                } else {
                    n->audio_start_delay -= step;
                }
            } else {
                n->previous_time = n->time;
                n->time += step * n->speed;
            }
            if (pause_triggered) n->play_state = 0;
            if (n->audio_looped && std::isfinite(n->duration) && n->duration > 0.0 && n->time >= n->duration) {
                n->time = std::fmod(n->time, n->duration);
                if (n->time < 0.0) n->time += n->duration;
                n->audio_seek_dirty = true;
            }
        }

        const bool should_play = graph_playing && n->play_state == 1 && !node_done(n) &&
                                 n->audio_start_delay <= 0.0 && weight > 0.0f;
        if (!should_play) {
            stop_node_audio_voice(*n);
            return;
        }
        auto* clip = n->clip_id ? fast_object_cast<AudioClip>(find_object(n->clip_id)) : nullptr;
        if (!clip || clip->destroying) {
            stop_node_audio_voice(*n);
            return;
        }
        auto clip_data = audio::clip_audio(clip);
        if (!clip_data) {
            stop_node_audio_voice(*n);
            return;
        }
        audio::Mixer* m = audio::mixer();
        if (!m) {
            stop_node_audio_voice(*n);
            return;
        }
        if (!n->audio_voice) n->audio_voice = make_playable_audio_voice();
        const int prev_bus_id = n->audio_voice->bus_id;
        const float prev_bus_input_scale = n->audio_voice->bus_input_scale;
        int new_bus_id = 0;
        float new_bus_input_scale = 1.0f;

        const float target_vol = target ? std::clamp(target->source.volume, 0.0f, 1.0f) : 1.0f;
        const float target_pan = target ? target->source.pan : 0.0f;
        const float target_pitch = target ? target->source.pitch : 1.0f;
        const bool target_muted =
            target && (target->source.mute || !target->enabled ||
                       (target->game_object && !target->game_object->active_in_hierarchy()));

        n->audio_voice->volume = std::clamp(n->audio_volume, 0.0f, 1.0f) * std::clamp(weight, 0.0f, 1.0f) * target_vol;
        n->audio_voice->pan = std::clamp(n->audio_stereo_pan + target_pan, -1.0f, 1.0f);
        n->audio_voice->pitch = float(n->speed) * target_pitch;
        n->audio_voice->mute = target_muted;
        n->audio_voice->loop = n->audio_looped;
        if (target) {
            audio::route_source(target);
            new_bus_id = target->source.bus_id;
            new_bus_input_scale = target->source.bus_input_scale;
            n->audio_voice->priority = target->source.priority;
            n->audio_voice->ignore_listener_pause = target->source.ignore_listener_pause;
            const float blend = std::clamp(std::max(n->audio_spatial_blend, target->spatial.blend), 0.0f, 1.0f);
            n->audio_voice->attenuation = blend > 0.0f ? target->source.attenuation : 1.0f;
            n->audio_voice->spatial_pan = blend > 0.0f ? target->source.spatial_pan : audio::SpatialPan{};
            n->audio_voice->spatial_pan.blend = blend;
        } else {
            n->audio_voice->attenuation = 1.0f;
            n->audio_voice->spatial_pan = audio::SpatialPan{};
        }
        sanitize_audio_bus(new_bus_id, new_bus_input_scale);

        const int rate = clip_data->rate() > 0 ? clip_data->rate() : (clip->frequency > 0 ? clip->frequency : m->rate());
        int64_t sample_frame = 0;
        audio::seconds_to_sample(float(std::max(0.0, n->time)), rate, sample_frame);
        const bool seek_voice = n->audio_seek_dirty || (n->speed > 0.0 && n->time < n->previous_time) ||
                                (n->speed < 0.0 && n->time > n->previous_time);
        n->audio_seek_dirty = false;
        if (!n->audio_voice_playing || !n->audio_voice->active) {
            m->set_clip(*n->audio_voice, clip_data);
            m->set_loop(*n->audio_voice, n->audio_looped);
            m->set_source_bus(*n->audio_voice, new_bus_id, new_bus_input_scale);
            n->audio_voice->start_frame = sample_frame;
            m->update_params(*n->audio_voice);
            m->play(*n->audio_voice);
            n->audio_voice_playing = true;
        } else {
            if (prev_bus_id != new_bus_id || prev_bus_input_scale != new_bus_input_scale) {
                m->set_source_bus(*n->audio_voice, new_bus_id, new_bus_input_scale);
            }
            if (n->audio_voice->paused) m->unpause(*n->audio_voice);
            m->set_loop(*n->audio_voice, n->audio_looped);
            m->update_params(*n->audio_voice);
            if (seek_voice) m->set_position(*n->audio_voice, sample_frame);
        }
        return;
    }

    // Generic/other passthrough nodes: propagate evaluation to children.
    for (const InputPort& p : n->inputs) {
        if (PlayableNode* child = node_of(&p.source))
            evaluate_audio_node(child, weight * std::max(0.0f, p.weight), dt, node_active, target, depth + 1);
    }
}

void evaluate_graph_outputs(const GraphKey& gkey, double dt, bool graph_playing) {
    auto& r = registry();
    auto it = r.graphs.find(gkey);
    if (it == r.graphs.end()) return;
    // Snapshot output slots in case evaluation modifies anything.
    const std::vector<uint32_t> out_slots = it->second.output_slots;
    for (uint32_t slot : out_slots) {
        if (slot >= r.outputs.size()) continue;
        PlayableOutput& o = r.outputs[slot];
        if (!o.alive || !(o.graph == gkey) || o.kind != OutputKind::Audio) continue;
        auto* target = o.target_audio_source_id
                           ? fast_object_cast<audio::AudioSourceComponent>(find_object(o.target_audio_source_id))
                           : nullptr;
        if (target && target->destroying) target = nullptr;
        if (PlayableNode* src = node_of(&o.source_playable))
            evaluate_audio_node(src, std::clamp(o.weight, 0.0f, 1.0f), dt, graph_playing, target, 0);
    }
}

const MethodInfo* find_method_hier(Il2CppClass* k, const char* name, int argc) {
    for (; k; k = il2cpp::il2cpp_class_get_parent ? il2cpp::il2cpp_class_get_parent(k) : nullptr) {
        if (const MethodInfo* m = il2cpp::il2cpp_class_get_method_from_name(k, name, argc)) return m;
    }
    return nullptr;
}

bool create_anim_clip_playable_impl(const ManagedHandle* graph, AnimationClip* clip, ManagedHandle* handle) {
    PlayableNode* n = nullptr;
    if (!create_node(graph, NodeKind::AnimationClip, handle, &n)) return false;
    if (clip) {
        n->clip_id = clip->instance_id;
        n->duration = double(clip->length);
        n->loop_time = clip->loop_time;
    } else {
        n->duration = 0.0;
    }
    return true;
}

bool create_audio_clip_playable_impl(const ManagedHandle* graph, AudioClip* clip, bool looping, ManagedHandle* handle) {
    PlayableNode* n = nullptr;
    if (!create_node(graph, NodeKind::AudioClip, handle, &n)) return false;
    n->audio_looped = looping;
    n->loop_time = looping;
    if (clip) {
        n->clip_id = clip->instance_id;
        n->duration = clip->length > 0.0f ? double(clip->length) : std::numeric_limits<double>::infinity();
    } else {
        n->duration = 0.0;
    }
    return true;
}

void set_audio_clip_impl(const ManagedHandle* handle, AudioClip* clip) {
    PlayableNode* n = node_of(handle);
    if (!n) return;
    const int32_t new_id = clip ? clip->instance_id : 0;
    if (n->clip_id != new_id) stop_node_audio_voice(*n);
    n->clip_id = new_id;
    if (clip && clip->length > 0.0f) n->duration = double(clip->length);
}

AudioClip* get_audio_clip_impl(const ManagedHandle* handle) {
    PlayableNode* n = node_of(handle);
    if (!n || !n->clip_id) return nullptr;
    return fast_object_cast<AudioClip>(find_object(n->clip_id));
}

// The signature used for icall lookup omits the return type. Unity 2020-2022 PlayableOutputHandle *_Injected
// object getters return a managed wrapper directly (IL2CPP_TYPE_CLASS), whereas Unity 6 returns an IntPtr
// GCHandle (IL2CPP_TYPE_I) for UnmarshalUnityObject.
bool playable_output_getter_returns_wrapper(const char* method_name, int argc) {
    if (!il2cpp::il2cpp_class_get_method_from_name || !il2cpp::il2cpp_method_get_return_type ||
        !il2cpp::il2cpp_type_get_type) {
        return false;
    }
    Il2CppClass* k = managed::find_class("UnityEngine.Playables", "PlayableOutputHandle");
    const MethodInfo* m = k ? il2cpp::il2cpp_class_get_method_from_name(k, method_name, argc) : nullptr;
    if (!m) return false;
    const Il2CppType* ret = il2cpp::il2cpp_method_get_return_type(m);
    return ret && il2cpp::il2cpp_type_get_type(ret) == IL2CPP_TYPE_CLASS;
}

intptr_t return_playable_output_object(Object* obj, bool direct_wrapper) {
    if (!obj || obj->destroying) return 0;
    if (direct_wrapper) return reinterpret_cast<intptr_t>(managed::wrapper_of(obj));
    return managed::return_object(obj);
}

}  // namespace

namespace radical::bindings {

void playables_release_graph(player::PlayableGraphHandle graph) {
    if (!graph.handle) return;
    const GraphKey gkey{graph.handle, graph.version};
    auto& r = registry();
    if (auto it = r.graphs.find(gkey); it != r.graphs.end()) {
        for (uint32_t ns : it->second.node_slots) release_node_slot(r, ns);
        for (uint32_t os : it->second.output_slots) release_output_slot(r, os);
        r.graphs.erase(it);
    }
}

void playables_stop_graph_audio(player::PlayableGraphHandle graph) {
    if (!graph.handle) return;
    stop_graph_audio(GraphKey{graph.handle, graph.version});
}

}  // namespace radical::bindings

// --- PlayableDirector.playableGraph & PlayOnFrame -------------------------------------------

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::GetGraphHandle_Injected(System.IntPtr,UnityEngine.Playables.PlayableGraph&)",
              void, director_get_graph_handle, (intptr_t self, ManagedHandle* ret)) {
    store(ret, player::director_graph(object_cast<PlayableDirector>(self)));
}

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::GetGraphHandle_Injected(UnityEngine.Playables.PlayableGraph&)",
              void, director_get_graph_handle_direct, (Il2CppObject* self, ManagedHandle* ret)) {
    director_get_graph_handle(managed::cached_ptr(self), ret);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::PlayOnFrame_Injected(System.IntPtr,UnityEngine.Playables.FrameRate&)",
              void, director_play_on_frame, (intptr_t self, ManagedFrameRate* frame_rate)) {
    auto* pd = object_cast<PlayableDirector>(self);
    if (!pd) return;
    player::director_play(pd);
    const PlayableGraphHandle g = player::director_graph(pd);
    if (g.handle && frame_rate) {
        auto& gs = registry().graphs[GraphKey{g.handle, g.version}];
        gs.match_frame_rate = true;
        gs.frame_rate = frame_rate->rate;
    }
}

// --- PlayableGraph --------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::Create_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Playables.PlayableGraph&)",
              void, playable_graph_create_span, (managed::ManagedSpanWrapper* name, ManagedHandle* ret)) {
    create_standalone_graph(managed::to_utf8(name), ret);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::Create_Injected(System.String,UnityEngine.Playables.PlayableGraph&)",
              void, playable_graph_create_string, (Il2CppString* name, ManagedHandle* ret)) {
    create_standalone_graph(managed::to_utf8(name), ret);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::Destroy()", void, playable_graph_destroy, (ManagedHandle* self)) {
    if (!self) return;
    if (StandaloneGraph* sg = standalone_graph_of(self)) {
        const GraphKey gkey{self->handle, self->version};
        const uint32_t slot = uint32_t(self->handle - kStandaloneGraphBase);
        sg->alive = false;
        sg->name.clear();
        auto& r = registry();
        r.free_standalone_graphs.push_back(slot);
        if (auto it = r.graphs.find(gkey); it != r.graphs.end()) {
            for (uint32_t ns : it->second.node_slots) release_node_slot(r, ns);
            for (uint32_t os : it->second.output_slots) release_output_slot(r, os);
            r.graphs.erase(it);
        }
        return;
    }
    if (PlayableDirector* pd = director_of(self, "PlayableGraph.Destroy")) player::director_stop(pd);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::Destroy_Injected(UnityEngine.Playables.PlayableGraph&)", void,
              playable_graph_destroy_injected, (ManagedHandle* self)) {
    playable_graph_destroy(self);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::Play()", void, playable_graph_play, (ManagedHandle* self)) {
    if (StandaloneGraph* sg = standalone_graph_of(self)) {
        sg->playing = true;
        return;
    }
    if (PlayableDirector* pd = director_of(self, "PlayableGraph.Play")) player::director_play(pd);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::Play_Injected(UnityEngine.Playables.PlayableGraph&)", void,
              playable_graph_play_injected, (ManagedHandle* self)) {
    playable_graph_play(self);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::Stop()", void, playable_graph_stop, (ManagedHandle* self)) {
    if (!self) return;
    if (StandaloneGraph* sg = standalone_graph_of(self)) {
        sg->playing = false;
        stop_graph_audio({self->handle, self->version});
        return;
    }
    if (PlayableDirector* pd = director_of(self, "PlayableGraph.Stop")) {
        player::director_pause(pd);
        stop_graph_audio({self->handle, self->version});
    }
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::Stop_Injected(UnityEngine.Playables.PlayableGraph&)", void,
              playable_graph_stop_injected, (ManagedHandle* self)) {
    playable_graph_stop(self);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::IsValid()", bool, playable_graph_is_valid, (ManagedHandle* self)) {
    return self && graph_live({self->handle, self->version});
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::IsValid_Injected(UnityEngine.Playables.PlayableGraph&)", bool,
              playable_graph_is_valid_injected, (ManagedHandle* self)) {
    return playable_graph_is_valid(self);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::IsPlaying()", bool, playable_graph_is_playing,
              (ManagedHandle* self)) {
    if (StandaloneGraph* sg = standalone_graph_of(self)) return sg->playing;
    PlayableDirector* pd = director_of(self, "PlayableGraph.IsPlaying");
    return pd && pd->play_state == 1;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::IsPlaying_Injected(UnityEngine.Playables.PlayableGraph&)", bool,
              playable_graph_is_playing_injected, (ManagedHandle* self)) {
    return playable_graph_is_playing(self);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::IsDone()", bool, playable_graph_is_done, (ManagedHandle* self)) {
    if (standalone_graph_of(self)) {
        auto& r = registry();
        auto it = r.graphs.find({self->handle, self->version});
        if (it == r.graphs.end() || it->second.node_slots.empty()) return false;
        for (uint32_t slot : it->second.node_slots) {
            if (slot < r.nodes.size() && r.nodes[slot].alive && !node_done(&r.nodes[slot])) return false;
        }
        return true;
    }
    PlayableDirector* pd = director_of(self, "PlayableGraph.IsDone");
    return pd && root_done(pd);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::IsDone_Injected(UnityEngine.Playables.PlayableGraph&)", bool,
              playable_graph_is_done_injected, (ManagedHandle* self)) {
    return playable_graph_is_done(self);
}

// Advances the timeline by dt, whatever its update mode: how a Manual director moves.
RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::Evaluate(System.Single)", void, playable_graph_evaluate,
              (ManagedHandle* self, float dt)) {
    if (!self) return;
    if (StandaloneGraph* sg = standalone_graph_of(self)) {
        evaluate_graph_outputs({self->handle, self->version}, double(dt), sg->playing || dt > 0.0f);
        return;
    }
    if (PlayableDirector* pd = director_of(self, "PlayableGraph.Evaluate")) {
        const GraphKey gkey{self->handle, self->version};
        player::director_advance(pd, double(dt));
        if (graph_live(gkey)) evaluate_graph_outputs(gkey, double(dt), pd->play_state == 1 || dt > 0.0f);
    }
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::Evaluate_Injected(UnityEngine.Playables.PlayableGraph&,System.Single)",
              void, playable_graph_evaluate_injected, (ManagedHandle* self, float dt)) {
    playable_graph_evaluate(self, dt);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::GetTimeUpdateMode()", int32_t, playable_graph_get_update_mode,
              (ManagedHandle* self)) {
    if (StandaloneGraph* sg = standalone_graph_of(self)) return sg->update_mode;
    PlayableDirector* pd = director_of(self, "PlayableGraph.GetTimeUpdateMode");
    return pd ? pd->update_mode : 1;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::GetTimeUpdateMode_Injected(UnityEngine.Playables.PlayableGraph&)",
              int32_t, playable_graph_get_update_mode_injected, (ManagedHandle* self)) {
    return playable_graph_get_update_mode(self);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::SetTimeUpdateMode(UnityEngine.Playables.DirectorUpdateMode)", void,
              playable_graph_set_update_mode, (ManagedHandle* self, int32_t mode)) {
    if (StandaloneGraph* sg = standalone_graph_of(self)) {
        sg->update_mode = mode;
        return;
    }
    if (PlayableDirector* pd = director_of(self, "PlayableGraph.SetTimeUpdateMode")) pd->update_mode = mode;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::SetTimeUpdateMode_Injected(UnityEngine.Playables.PlayableGraph&,UnityEngine.Playables.DirectorUpdateMode)",
              void, playable_graph_set_update_mode_injected, (ManagedHandle* self, int32_t mode)) {
    playable_graph_set_update_mode(self, mode);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::GetPlayableCount()", int32_t, playable_graph_playable_count,
              (ManagedHandle* self)) {
    if (!self) return 0;
    auto& r = registry();
    if (standalone_graph_of(self)) {
        auto it = r.graphs.find({self->handle, self->version});
        return it != r.graphs.end() ? int32_t(it->second.node_slots.size()) : 0;
    }
    if (!director_of(self, "PlayableGraph.GetPlayableCount")) return 0;
    auto it = r.graphs.find({self->handle, self->version});
    const int32_t extra = it != r.graphs.end() ? int32_t(it->second.node_slots.size()) : 0;
    return 1 + extra;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::GetPlayableCount_Injected(UnityEngine.Playables.PlayableGraph&)",
              int32_t, playable_graph_playable_count_injected, (ManagedHandle* self)) {
    return playable_graph_playable_count(self);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::GetRootPlayableCount()", int32_t, playable_graph_root_count,
              (ManagedHandle* self)) {
    if (!self) return 0;
    if (standalone_graph_of(self)) {
        auto& r = registry();
        auto it = r.graphs.find({self->handle, self->version});
        if (it == r.graphs.end()) return 0;
        int32_t count = 0;
        for (uint32_t slot : it->second.node_slots) {
            if (slot >= r.nodes.size() || !r.nodes[slot].alive) continue;
            bool connected_out = false;
            for (const OutputPort& op : r.nodes[slot].outputs)
                if (op.destination.handle) connected_out = true;
            if (!connected_out) count++;
        }
        return count;
    }
    return director_of(self, "PlayableGraph.GetRootPlayableCount") ? 1 : 0;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::GetRootPlayableCount_Injected(UnityEngine.Playables.PlayableGraph&)",
              int32_t, playable_graph_root_count_injected, (ManagedHandle* self)) {
    return playable_graph_root_count(self);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::GetOutputCount()", int32_t, playable_graph_output_count,
              (ManagedHandle* self)) {
    if (!self || !graph_live({self->handle, self->version})) {
        if (self && self->handle && !is_standalone_graph_handle(self))
            director_of(self, "PlayableGraph.GetOutputCount");
        return 0;
    }
    auto& r = registry();
    auto it = r.graphs.find({self->handle, self->version});
    return it != r.graphs.end() ? int32_t(it->second.output_slots.size()) : 0;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::GetOutputCount_Injected(UnityEngine.Playables.PlayableGraph&)",
              int32_t, playable_graph_output_count_injected, (ManagedHandle* self)) {
    return playable_graph_output_count(self);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::GetOutputInternal(System.Int32,UnityEngine.Playables.PlayableOutputHandle&)",
              bool, playable_graph_get_output_internal, (ManagedHandle* self, int32_t index, ManagedHandle* handle)) {
    clear_handle(handle);
    if (!self || index < 0 || !graph_live({self->handle, self->version})) return false;
    auto& r = registry();
    auto it = r.graphs.find({self->handle, self->version});
    if (it == r.graphs.end() || size_t(index) >= it->second.output_slots.size()) return false;
    const uint32_t slot = it->second.output_slots[size_t(index)];
    if (slot >= r.outputs.size() || !r.outputs[slot].alive) return false;
    if (handle) *handle = {kOutputHandleBase + intptr_t(slot), r.outputs[slot].version};
    return true;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::GetOutputInternal_Injected(UnityEngine.Playables.PlayableGraph&,System.Int32,UnityEngine.Playables.PlayableOutputHandle&)",
              bool, playable_graph_get_output_internal_injected,
              (ManagedHandle* self, int32_t index, ManagedHandle* handle)) {
    return playable_graph_get_output_internal(self, index, handle);
}

// The timeline is the one root playable; any other index is a null handle.
RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::GetRootPlayableInternal_Injected(UnityEngine.Playables.PlayableGraph&,System.Int32,UnityEngine.Playables.PlayableHandle&)",
              void, playable_graph_get_root, (ManagedHandle* self, int32_t index, ManagedHandle* ret)) {
    clear_handle(ret);
    if (!self || index < 0) return;
    if (standalone_graph_of(self)) {
        auto& r = registry();
        auto it = r.graphs.find({self->handle, self->version});
        if (it == r.graphs.end()) return;
        int32_t cur = 0;
        for (uint32_t slot : it->second.node_slots) {
            if (slot >= r.nodes.size() || !r.nodes[slot].alive) continue;
            bool connected_out = false;
            for (const OutputPort& op : r.nodes[slot].outputs)
                if (op.destination.handle) connected_out = true;
            if (connected_out) continue;
            if (cur == index) {
                if (ret) *ret = {kNodeHandleBase + intptr_t(slot), r.nodes[slot].version};
                return;
            }
            cur++;
        }
        return;
    }
    PlayableDirector* pd = director_of(self, "PlayableGraph.GetRootPlayable");
    if (pd && index != 0)
        once("PlayableGraph.GetRootPlayable(" + std::to_string(index) + "): a director's graph has one root");
    store(ret, pd && index == 0 ? player::director_graph(pd) : PlayableGraphHandle{});
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::CreatePlayableHandle_Injected(UnityEngine.Playables.PlayableGraph&,UnityEngine.Playables.PlayableHandle&)",
              void, playable_graph_create_playable_handle, (ManagedHandle* self, ManagedHandle* ret)) {
    create_node(self, NodeKind::Generic, ret);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::CreateScriptOutputInternal_Injected(UnityEngine.Playables.PlayableGraph&,System.String,UnityEngine.Playables.PlayableOutputHandle&)",
              bool, playable_graph_create_script_output,
              (ManagedHandle* self, Il2CppString* name, ManagedHandle* ret)) {
    return create_output(self, OutputKind::Script, name, ret);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::CreateScriptOutputInternal_Injected(UnityEngine.Playables.PlayableGraph&,UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Playables.PlayableOutputHandle&)",
              bool, playable_graph_create_script_output_span,
              (ManagedHandle* self, managed::ManagedSpanWrapper* name, ManagedHandle* ret)) {
    return create_output_span(self, OutputKind::Script, name, ret);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::ConnectInternal_Injected(UnityEngine.Playables.PlayableGraph&,UnityEngine.Playables.PlayableHandle&,System.Int32,UnityEngine.Playables.PlayableHandle&,System.Int32)",
              bool, playable_graph_connect_internal,
              (ManagedHandle* self, ManagedHandle* source, int32_t source_output_port, ManagedHandle* destination,
               int32_t destination_input_port)) {
    if (!self || !source || !destination || destination_input_port < 0 || source_output_port < 0) return false;
    const GraphKey gkey{self->handle, self->version};
    if (!graph_live(gkey)) return false;
    if (!handle_belongs_to_graph(source, gkey) || !handle_belongs_to_graph(destination, gkey)) return false;
    auto* dst_inputs = inputs_of(destination);
    if (!dst_inputs || size_t(destination_input_port) >= dst_inputs->size()) return false;
    disconnect_input_port(destination, destination_input_port);
    InputPort& port = (*dst_inputs)[size_t(destination_input_port)];
    port.source = *source;
    port.source_output_port = source_output_port;
    if (PlayableNode* src = node_of(source)) {
        if (size_t(source_output_port) >= src->outputs.size()) src->outputs.resize(size_t(source_output_port) + 1);
        src->outputs[size_t(source_output_port)] = {*destination, destination_input_port};
    }
    return true;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::DisconnectInternal_Injected(UnityEngine.Playables.PlayableGraph&,UnityEngine.Playables.PlayableHandle&,System.Int32)",
              void, playable_graph_disconnect_internal,
              (ManagedHandle* self, ManagedHandle* input, int32_t input_port)) {
    if (!self || !input || input_port < 0) return;
    const GraphKey gkey{self->handle, self->version};
    if (!graph_live(gkey) || !handle_belongs_to_graph(input, gkey)) return;
    disconnect_input_port(input, input_port);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::DestroyPlayableInternal_Injected(UnityEngine.Playables.PlayableGraph&,UnityEngine.Playables.PlayableHandle&)",
              void, playable_graph_destroy_playable, (ManagedHandle* self, ManagedHandle* playable)) {
    if (!self || !playable) return;
    const GraphKey gkey{self->handle, self->version};
    if (!graph_live(gkey)) return;
    destroy_node_in_graph(gkey, playable, false);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::DestroySubgraphInternal_Injected(UnityEngine.Playables.PlayableGraph&,UnityEngine.Playables.PlayableHandle&)",
              void, playable_graph_destroy_subgraph, (ManagedHandle* self, ManagedHandle* playable)) {
    if (!self || !playable) return;
    const GraphKey gkey{self->handle, self->version};
    if (!graph_live(gkey)) return;
    destroy_node_in_graph(gkey, playable, true);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::DestroyOutputInternal_Injected(UnityEngine.Playables.PlayableGraph&,UnityEngine.Playables.PlayableOutputHandle&)",
              void, playable_graph_destroy_output, (ManagedHandle* self, ManagedHandle* handle)) {
    if (!self || !handle) return;
    const GraphKey gkey{self->handle, self->version};
    PlayableOutput* o = output_of(handle);
    if (!o || !(o->graph == gkey)) return;
    auto& r = registry();
    const uint32_t slot = uint32_t(handle->handle - kOutputHandleBase);
    release_output_slot(r, slot);
    if (auto it = r.graphs.find(gkey); it != r.graphs.end()) {
        auto& slots = it->second.output_slots;
        slots.erase(std::remove(slots.begin(), slots.end(), slot), slots.end());
    }
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::GetResolver()", Il2CppObject*, playable_graph_get_resolver,
              (ManagedHandle* self)) {
    if (!self || !graph_live({self->handle, self->version})) return nullptr;
    auto& r = registry();
    if (auto it = r.graphs.find({self->handle, self->version}); it != r.graphs.end()) {
        if (Il2CppObject* custom = it->second.custom_resolver.get()) return custom;
    }
    if (PlayableDirector* pd = director_of(self, "PlayableGraph.GetResolver")) return managed::wrapper_of(pd);
    return nullptr;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::GetResolver_Injected(UnityEngine.Playables.PlayableGraph&)",
              Il2CppObject*, playable_graph_get_resolver_injected, (ManagedHandle* self)) {
    return playable_graph_get_resolver(self);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::SetResolver(UnityEngine.IExposedPropertyTable)", void,
              playable_graph_set_resolver, (ManagedHandle* self, Il2CppObject* value)) {
    if (!self || !graph_live({self->handle, self->version})) return;
    registry().graphs[{self->handle, self->version}].custom_resolver.set(value);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::SetResolver_Injected(UnityEngine.Playables.PlayableGraph&,UnityEngine.IExposedPropertyTable)",
              void, playable_graph_set_resolver_injected, (ManagedHandle* self, Il2CppObject* value)) {
    playable_graph_set_resolver(self, value);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::IsMatchFrameRateEnabled()", bool,
              playable_graph_is_match_frame_rate_enabled, (ManagedHandle* self)) {
    if (!self || !graph_live({self->handle, self->version})) return false;
    auto& r = registry();
    auto it = r.graphs.find({self->handle, self->version});
    return it != r.graphs.end() && it->second.match_frame_rate;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::IsMatchFrameRateEnabled_Injected(UnityEngine.Playables.PlayableGraph&)",
              bool, playable_graph_is_match_frame_rate_enabled_injected, (ManagedHandle* self)) {
    return playable_graph_is_match_frame_rate_enabled(self);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::EnableMatchFrameRate_Injected(UnityEngine.Playables.PlayableGraph&,UnityEngine.Playables.FrameRate&)",
              void, playable_graph_enable_match_frame_rate, (ManagedHandle* self, ManagedFrameRate* frame_rate)) {
    if (!self || !graph_live({self->handle, self->version})) return;
    auto& gs = registry().graphs[{self->handle, self->version}];
    gs.match_frame_rate = true;
    gs.frame_rate = frame_rate ? frame_rate->rate : 0;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::DisableMatchFrameRate()", void,
              playable_graph_disable_match_frame_rate, (ManagedHandle* self)) {
    if (!self || !graph_live({self->handle, self->version})) return;
    auto& r = registry();
    if (auto it = r.graphs.find({self->handle, self->version}); it != r.graphs.end())
        it->second.match_frame_rate = false;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::DisableMatchFrameRate_Injected(UnityEngine.Playables.PlayableGraph&)",
              void, playable_graph_disable_match_frame_rate_injected, (ManagedHandle* self)) {
    playable_graph_disable_match_frame_rate(self);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::GetFrameRate_Injected(UnityEngine.Playables.PlayableGraph&,UnityEngine.Playables.FrameRate&)",
              void, playable_graph_get_frame_rate, (ManagedHandle* self, ManagedFrameRate* ret)) {
    if (!ret) return;
    ret->rate = 0;
    if (!self || !graph_live({self->handle, self->version})) return;
    auto& r = registry();
    if (auto it = r.graphs.find({self->handle, self->version}); it != r.graphs.end()) ret->rate = it->second.frame_rate;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::SynchronizeEvaluation_Injected(UnityEngine.Playables.PlayableGraph&,UnityEngine.Playables.PlayableGraph&)",
              void, playable_graph_synchronize_evaluation, (ManagedHandle* self, ManagedHandle* playable)) {
    (void)self;
    (void)playable;
}

// --- PlayableHandle (director root or created graph node) -----------------------------------

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::IsNull()", bool, playable_handle_is_null, (ManagedHandle* self)) {
    return !self || !self->handle;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::IsNull_Injected(UnityEngine.Playables.PlayableHandle&)", bool,
              playable_handle_is_null_injected, (ManagedHandle* self)) {
    return playable_handle_is_null(self);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::IsValid()", bool, playable_handle_is_valid,
              (ManagedHandle* self)) {
    if (!self || !self->handle) return false;
    if (node_of(self)) return true;
    if (is_standalone_graph_handle(self)) return false;
    return player::director_of_graph(PlayableGraphHandle{self->handle, self->version}) != nullptr;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::IsValid_Injected(UnityEngine.Playables.PlayableHandle&)", bool,
              playable_handle_is_valid_injected, (ManagedHandle* self)) {
    return playable_handle_is_valid(self);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetGraph_Injected(UnityEngine.Playables.PlayableHandle&,UnityEngine.Playables.PlayableGraph&)",
              void, playable_handle_get_graph, (ManagedHandle* self, ManagedHandle* ret)) {
    if (PlayableNode* n = node_of(self)) {
        if (ret) *ret = {n->graph.handle, n->graph.version};
        return;
    }
    PlayableDirector* pd = director_of(self, "PlayableHandle.GetGraph");
    store(ret, pd ? player::director_graph(pd) : PlayableGraphHandle{});
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetPlayableType()", Il2CppObject*, playable_handle_get_type,
              (ManagedHandle* self)) {
    if (PlayableNode* n = node_of(self)) {
        if (Il2CppObject* inst = n->script_instance.get(); inst && il2cpp::il2cpp_object_get_class)
            return reflection_type_of(il2cpp::il2cpp_object_get_class(inst));
        Il2CppClass* k = nullptr;
        switch (n->kind) {
            case NodeKind::AnimationClip:
                k = managed::find_class("UnityEngine.Animations", "AnimationClipPlayable");
                break;
            case NodeKind::AnimationMixer:
                k = managed::find_class("UnityEngine.Animations", "AnimationMixerPlayable");
                break;
            case NodeKind::AnimationLayerMixer:
                k = managed::find_class("UnityEngine.Animations", "AnimationLayerMixerPlayable");
                break;
            case NodeKind::AnimationMotionXToDelta:
                k = managed::find_class("UnityEngine.Animations", "AnimationMotionXToDeltaPlayable");
                break;
            case NodeKind::AnimationOffset:
                k = managed::find_class("UnityEngine.Animations", "AnimationOffsetPlayable");
                break;
            case NodeKind::AnimationRemoveScale:
                k = managed::find_class("UnityEngine.Animations", "AnimationRemoveScalePlayable");
                break;
            case NodeKind::AudioClip:
                k = managed::find_class("UnityEngine.Audio", "AudioClipPlayable");
                break;
            case NodeKind::AudioMixer:
                k = managed::find_class("UnityEngine.Audio", "AudioMixerPlayable");
                break;
            case NodeKind::Generic:
                k = managed::find_class("UnityEngine.Playables", "Playable");
                break;
        }
        return reflection_type_of(k);
    }
    if (director_of(self, "PlayableHandle.GetPlayableType"))
        return reflection_type_of(managed::find_class("UnityEngine.Playables", "Playable"));
    return nullptr;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetPlayableType_Injected(UnityEngine.Playables.PlayableHandle&)",
              Il2CppObject*, playable_handle_get_type_injected, (ManagedHandle* self)) {
    return playable_handle_get_type(self);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetScriptInstance()", Il2CppObject*,
              playable_handle_get_script_instance, (ManagedHandle* self)) {
    if (PlayableNode* n = node_of(self)) return n->script_instance.get();
    return nullptr;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetScriptInstance_Injected(UnityEngine.Playables.PlayableHandle&)",
              Il2CppObject*, playable_handle_get_script_instance_injected, (ManagedHandle* self)) {
    return playable_handle_get_script_instance(self);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::SetScriptInstance(System.Object)", void,
              playable_handle_set_script_instance, (ManagedHandle* self, Il2CppObject* script_instance)) {
    if (PlayableNode* n = node_of(self)) n->script_instance.set(script_instance);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::SetScriptInstance_Injected(UnityEngine.Playables.PlayableHandle&,System.Object)",
              void, playable_handle_set_script_instance_injected,
              (ManagedHandle* self, Il2CppObject* script_instance)) {
    playable_handle_set_script_instance(self, script_instance);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetSpeed()", double, playable_handle_get_speed,
              (ManagedHandle* self)) {
    if (PlayableNode* n = node_of(self)) return n->speed;
    PlayableDirector* pd = director_of(self, "PlayableHandle.GetSpeed");
    return pd ? pd->root_speed : 0.0;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetSpeed_Injected(UnityEngine.Playables.PlayableHandle&)", double,
              playable_handle_get_speed_injected, (ManagedHandle* self)) {
    return playable_handle_get_speed(self);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::SetSpeed(System.Double)", void, playable_handle_set_speed,
              (ManagedHandle* self, double value)) {
    if (PlayableNode* n = node_of(self)) {
        n->speed = value;
        return;
    }
    if (PlayableDirector* pd = director_of(self, "PlayableHandle.SetSpeed")) pd->root_speed = value;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::SetSpeed_Injected(UnityEngine.Playables.PlayableHandle&,System.Double)",
              void, playable_handle_set_speed_injected, (ManagedHandle* self, double value)) {
    playable_handle_set_speed(self, value);
}

// PlayState: 0 Paused, 1 Playing. The root's own state: a paused director's graph stops, its root stays Playing.
RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetPlayState()", int32_t, playable_handle_get_play_state,
              (ManagedHandle* self)) {
    if (PlayableNode* n = node_of(self)) return n->play_state;
    PlayableDirector* pd = director_of(self, "PlayableHandle.GetPlayState");
    return pd && !pd->root_paused ? 1 : 0;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetPlayState_Injected(UnityEngine.Playables.PlayableHandle&)",
              int32_t, playable_handle_get_play_state_injected, (ManagedHandle* self)) {
    return playable_handle_get_play_state(self);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::Play()", void, playable_handle_play, (ManagedHandle* self)) {
    if (PlayableNode* n = node_of(self)) {
        n->play_state = 1;
        return;
    }
    if (PlayableDirector* pd = director_of(self, "PlayableHandle.Play")) pd->root_paused = false;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::Play_Injected(UnityEngine.Playables.PlayableHandle&)", void,
              playable_handle_play_injected, (ManagedHandle* self)) {
    playable_handle_play(self);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::Pause()", void, playable_handle_pause, (ManagedHandle* self)) {
    if (PlayableNode* n = node_of(self)) {
        n->play_state = 0;
        stop_node_audio_voice(*n);
        return;
    }
    if (PlayableDirector* pd = director_of(self, "PlayableHandle.Pause")) pd->root_paused = true;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::Pause_Injected(UnityEngine.Playables.PlayableHandle&)", void,
              playable_handle_pause_injected, (ManagedHandle* self)) {
    playable_handle_pause(self);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetTime()", double, playable_handle_get_time,
              (ManagedHandle* self)) {
    if (PlayableNode* n = node_of(self)) return n->time;
    PlayableDirector* pd = director_of(self, "PlayableHandle.GetTime");
    return pd ? pd->time : 0.0;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetTime_Injected(UnityEngine.Playables.PlayableHandle&)", double,
              playable_handle_get_time_injected, (ManagedHandle* self)) {
    return playable_handle_get_time(self);
}

// Updates the root playable's time directly (no time_dirty hold; clears any pending director.time seek).
RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::SetTime(System.Double)", void, playable_handle_set_time,
              (ManagedHandle* self, double value)) {
    if (PlayableNode* n = node_of(self)) {
        set_node_time_recursive(n, value, 0);
        return;
    }
    if (PlayableDirector* pd = director_of(self, "PlayableHandle.SetTime")) player::director_set_root_time(pd, value);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::SetTime_Injected(UnityEngine.Playables.PlayableHandle&,System.Double)",
              void, playable_handle_set_time_injected, (ManagedHandle* self, double value)) {
    playable_handle_set_time(self, value);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetPreviousTime()", double, playable_handle_get_previous_time,
              (ManagedHandle* self)) {
    if (PlayableNode* n = node_of(self)) return n->previous_time;
    PlayableDirector* pd = director_of(self, "PlayableHandle.GetPreviousTime");
    return pd ? pd->root_previous_time : 0.0;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetPreviousTime_Injected(UnityEngine.Playables.PlayableHandle&)",
              double, playable_handle_get_previous_time_injected, (ManagedHandle* self)) {
    return playable_handle_get_previous_time(self);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetDuration()", double, playable_handle_get_duration,
              (ManagedHandle* self)) {
    if (PlayableNode* n = node_of(self)) return n->duration;
    PlayableDirector* pd = director_of(self, "PlayableHandle.GetDuration");
    return pd ? player::director_duration(pd) : 0.0;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetDuration_Injected(UnityEngine.Playables.PlayableHandle&)",
              double, playable_handle_get_duration_injected, (ManagedHandle* self)) {
    return playable_handle_get_duration(self);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::SetDuration(System.Double)", void, playable_handle_set_duration,
              (ManagedHandle* self, double value)) {
    if (PlayableNode* n = node_of(self)) {
        n->duration = value;
        return;
    }
    if (PlayableDirector* pd = director_of(self, "PlayableHandle.SetDuration")) pd->duration = value;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::SetDuration_Injected(UnityEngine.Playables.PlayableHandle&,System.Double)",
              void, playable_handle_set_duration_injected, (ManagedHandle* self, double value)) {
    playable_handle_set_duration(self, value);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::IsDone()", bool, playable_handle_is_done, (ManagedHandle* self)) {
    if (PlayableNode* n = node_of(self)) return node_done(n);
    PlayableDirector* pd = director_of(self, "PlayableHandle.IsDone");
    return pd && root_done(pd);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::IsDone_Injected(UnityEngine.Playables.PlayableHandle&)", bool,
              playable_handle_is_done_injected, (ManagedHandle* self)) {
    return playable_handle_is_done(self);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::SetDone(System.Boolean)", void, playable_handle_set_done,
              (ManagedHandle* self, bool value)) {
    if (PlayableNode* n = node_of(self)) {
        n->done = value;
        n->done_cleared = !value;
        if (value) stop_node_audio_voice(*n);
        return;
    }
    if (PlayableDirector* pd = director_of(self, "PlayableHandle.SetDone")) {
        pd->root_done = value;
        pd->root_done_cleared = !value;
    }
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::SetDone_Injected(UnityEngine.Playables.PlayableHandle&,System.Boolean)",
              void, playable_handle_set_done_injected, (ManagedHandle* self, bool value)) {
    playable_handle_set_done(self, value);
}

// DirectorWrapMode: 0 Hold, 1 Loop, 2 None.
RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetTimeWrapMode()", int32_t, playable_handle_get_wrap_mode,
              (ManagedHandle* self)) {
    if (PlayableNode* n = node_of(self)) return n->wrap_mode;
    PlayableDirector* pd = director_of(self, "PlayableHandle.GetTimeWrapMode");
    return pd ? pd->wrap_mode : 0;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetTimeWrapMode_Injected(UnityEngine.Playables.PlayableHandle&)",
              int32_t, playable_handle_get_wrap_mode_injected, (ManagedHandle* self)) {
    return playable_handle_get_wrap_mode(self);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::SetTimeWrapMode(UnityEngine.Playables.DirectorWrapMode)", void,
              playable_handle_set_wrap_mode, (ManagedHandle* self, int32_t mode)) {
    if (PlayableNode* n = node_of(self)) {
        n->wrap_mode = mode;
        return;
    }
    if (PlayableDirector* pd = director_of(self, "PlayableHandle.SetTimeWrapMode")) pd->wrap_mode = mode;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::SetTimeWrapMode_Injected(UnityEngine.Playables.PlayableHandle&,UnityEngine.Playables.DirectorWrapMode)",
              void, playable_handle_set_wrap_mode_injected, (ManagedHandle* self, int32_t mode)) {
    playable_handle_set_wrap_mode(self, mode);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetPropagateSetTime()", bool,
              playable_handle_get_propagate_set_time, (ManagedHandle* self)) {
    if (PlayableNode* n = node_of(self)) return n->propagate_set_time;
    return true;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetPropagateSetTime_Injected(UnityEngine.Playables.PlayableHandle&)",
              bool, playable_handle_get_propagate_set_time_injected, (ManagedHandle* self)) {
    return playable_handle_get_propagate_set_time(self);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::SetPropagateSetTime(System.Boolean)", void,
              playable_handle_set_propagate_set_time, (ManagedHandle* self, bool value)) {
    if (PlayableNode* n = node_of(self)) n->propagate_set_time = value;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::SetPropagateSetTime_Injected(UnityEngine.Playables.PlayableHandle&,System.Boolean)",
              void, playable_handle_set_propagate_set_time_injected, (ManagedHandle* self, bool value)) {
    playable_handle_set_propagate_set_time(self, value);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetTraversalMode()", int32_t, playable_handle_get_traversal_mode,
              (ManagedHandle* self)) {
    if (PlayableNode* n = node_of(self)) return n->traversal_mode;
    return 0;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetTraversalMode_Injected(UnityEngine.Playables.PlayableHandle&)",
              int32_t, playable_handle_get_traversal_mode_injected, (ManagedHandle* self)) {
    return playable_handle_get_traversal_mode(self);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::SetTraversalMode(UnityEngine.Playables.PlayableTraversalMode)",
              void, playable_handle_set_traversal_mode, (ManagedHandle* self, int32_t mode)) {
    if (PlayableNode* n = node_of(self)) n->traversal_mode = mode;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::SetTraversalMode_Injected(UnityEngine.Playables.PlayableHandle&,UnityEngine.Playables.PlayableTraversalMode)",
              void, playable_handle_set_traversal_mode_injected, (ManagedHandle* self, int32_t mode)) {
    playable_handle_set_traversal_mode(self, mode);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetInputCount()", int32_t, playable_handle_input_count,
              (ManagedHandle* self)) {
    if (const auto* in = inputs_of_const(self)) return int32_t(in->size());
    return 0;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetInputCount_Injected(UnityEngine.Playables.PlayableHandle&)",
              int32_t, playable_handle_input_count_injected, (ManagedHandle* self)) {
    return playable_handle_input_count(self);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::SetInputCount(System.Int32)", void,
              playable_handle_set_input_count, (ManagedHandle* self, int32_t value)) {
    if (value < 0) value = 0;
    auto* in = inputs_of(self);
    if (!in) return;
    for (size_t i = size_t(value); i < in->size(); ++i) disconnect_input_port(self, int32_t(i));
    in->resize(size_t(value));
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::SetInputCount_Injected(UnityEngine.Playables.PlayableHandle&,System.Int32)",
              void, playable_handle_set_input_count_injected, (ManagedHandle* self, int32_t value)) {
    playable_handle_set_input_count(self, value);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetInputHandle_Injected(UnityEngine.Playables.PlayableHandle&,System.Int32,UnityEngine.Playables.PlayableHandle&)",
              void, playable_handle_get_input_handle, (ManagedHandle* self, int32_t index, ManagedHandle* ret)) {
    clear_handle(ret);
    const auto* in = inputs_of_const(self);
    if (!in || index < 0 || size_t(index) >= in->size()) return;
    if (ret) *ret = (*in)[size_t(index)].source;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetInputWeightFromIndex(System.Int32)", float,
              playable_handle_get_input_weight_index, (ManagedHandle* self, int32_t index)) {
    const auto* in = inputs_of_const(self);
    if (!in || index < 0 || size_t(index) >= in->size()) return 0.0f;
    return (*in)[size_t(index)].weight;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetInputWeightFromIndex_Injected(UnityEngine.Playables.PlayableHandle&,System.Int32)",
              float, playable_handle_get_input_weight_index_injected, (ManagedHandle* self, int32_t index)) {
    return playable_handle_get_input_weight_index(self, index);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::SetInputWeightFromIndex(System.Int32,System.Single)", void,
              playable_handle_set_input_weight_index, (ManagedHandle* self, int32_t index, float weight)) {
    auto* in = inputs_of(self);
    if (!in || index < 0 || size_t(index) >= in->size()) return;
    (*in)[size_t(index)].weight = weight;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::SetInputWeightFromIndex_Injected(UnityEngine.Playables.PlayableHandle&,System.Int32,System.Single)",
              void, playable_handle_set_input_weight_index_injected,
              (ManagedHandle* self, int32_t index, float weight)) {
    playable_handle_set_input_weight_index(self, index, weight);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::SetInputWeight_Injected(UnityEngine.Playables.PlayableHandle&,UnityEngine.Playables.PlayableHandle&,System.Single)",
              void, playable_handle_set_input_weight_handle,
              (ManagedHandle* self, ManagedHandle* input, float weight)) {
    auto* in = inputs_of(self);
    if (!in || !input) return;
    for (InputPort& p : *in) {
        if (p.source == *input) p.weight = weight;
    }
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetOutputCount()", int32_t, playable_handle_output_count,
              (ManagedHandle* self)) {
    if (PlayableNode* n = node_of(self)) return int32_t(n->outputs.size());
    if (director_of(self, "PlayableHandle.GetOutputCount"))
        once("PlayableHandle.GetOutputCount: a director's root has no playable outputs here");
    return 0;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetOutputCount_Injected(UnityEngine.Playables.PlayableHandle&)",
              int32_t, playable_handle_output_count_injected, (ManagedHandle* self)) {
    return playable_handle_output_count(self);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::SetOutputCount(System.Int32)", void,
              playable_handle_set_output_count, (ManagedHandle* self, int32_t value)) {
    if (value < 0) value = 0;
    if (PlayableNode* n = node_of(self)) {
        for (size_t i = size_t(value); i < n->outputs.size(); ++i) {
            if (n->outputs[i].destination.handle)
                disconnect_input_port(&n->outputs[i].destination, n->outputs[i].destination_input_port);
        }
        n->outputs.resize(size_t(value));
    }
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::SetOutputCount_Injected(UnityEngine.Playables.PlayableHandle&,System.Int32)",
              void, playable_handle_set_output_count_injected, (ManagedHandle* self, int32_t value)) {
    playable_handle_set_output_count(self, value);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetOutputHandle_Injected(UnityEngine.Playables.PlayableHandle&,System.Int32,UnityEngine.Playables.PlayableHandle&)",
              void, playable_handle_get_output_handle, (ManagedHandle* self, int32_t index, ManagedHandle* ret)) {
    clear_handle(ret);
    PlayableNode* n = node_of(self);
    if (!n || index < 0 || size_t(index) >= n->outputs.size()) return;
    if (ret) *ret = n->outputs[size_t(index)].destination;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetInputPortFromOutputIndex(System.Int32)", int32_t,
              playable_handle_get_input_port_from_output_index, (ManagedHandle* self, int32_t index)) {
    PlayableNode* n = node_of(self);
    if (!n || index < 0 || size_t(index) >= n->outputs.size() || !n->outputs[size_t(index)].destination.handle)
        return -1;
    return n->outputs[size_t(index)].destination_input_port;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetInputPortFromOutputIndex_Injected(UnityEngine.Playables.PlayableHandle&,System.Int32)",
              int32_t, playable_handle_get_input_port_from_output_index_injected,
              (ManagedHandle* self, int32_t index)) {
    return playable_handle_get_input_port_from_output_index(self, index);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetOutputPortFromInputIndex(System.Int32)", int32_t,
              playable_handle_get_output_port_from_input_index, (ManagedHandle* self, int32_t index)) {
    const auto* in = inputs_of_const(self);
    if (!in || index < 0 || size_t(index) >= in->size() || !(*in)[size_t(index)].source.handle) return -1;
    return (*in)[size_t(index)].source_output_port;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetOutputPortFromInputIndex_Injected(UnityEngine.Playables.PlayableHandle&,System.Int32)",
              int32_t, playable_handle_get_output_port_from_input_index_injected,
              (ManagedHandle* self, int32_t index)) {
    return playable_handle_get_output_port_from_input_index(self, index);
}

// --- PlayableOutputHandle -------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Playables.PlayableOutputHandle::IsNull()", bool, playable_output_is_null,
              (ManagedHandle* self)) {
    return !self || !self->handle;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableOutputHandle::IsNull_Injected(UnityEngine.Playables.PlayableOutputHandle&)",
              bool, playable_output_is_null_injected, (ManagedHandle* self)) {
    return playable_output_is_null(self);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableOutputHandle::IsValid()", bool, playable_output_is_valid,
              (ManagedHandle* self)) {
    return output_of(self) != nullptr;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableOutputHandle::IsValid_Injected(UnityEngine.Playables.PlayableOutputHandle&)",
              bool, playable_output_is_valid_injected, (ManagedHandle* self)) {
    return playable_output_is_valid(self);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableOutputHandle::GetPlayableOutputType()", Il2CppObject*,
              playable_output_get_type, (ManagedHandle* self)) {
    PlayableOutput* o = output_of(self);
    if (!o) return nullptr;
    Il2CppClass* k = nullptr;
    switch (o->kind) {
        case OutputKind::Animation:
            k = managed::find_class("UnityEngine.Animations", "AnimationPlayableOutput");
            break;
        case OutputKind::Audio:
            k = managed::find_class("UnityEngine.Audio", "AudioPlayableOutput");
            break;
        case OutputKind::Script:
            k = managed::find_class("UnityEngine.Playables", "ScriptPlayableOutput");
            break;
    }
    return reflection_type_of(k);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableOutputHandle::GetPlayableOutputType_Injected(UnityEngine.Playables.PlayableOutputHandle&)",
              Il2CppObject*, playable_output_get_type_injected, (ManagedHandle* self)) {
    return playable_output_get_type(self);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableOutputHandle::GetSourcePlayable_Injected(UnityEngine.Playables.PlayableOutputHandle&,UnityEngine.Playables.PlayableHandle&)",
              void, playable_output_get_source_playable, (ManagedHandle* self, ManagedHandle* ret)) {
    clear_handle(ret);
    if (PlayableOutput* o = output_of(self); o && ret) *ret = o->source_playable;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableOutputHandle::SetSourcePlayable_Injected(UnityEngine.Playables.PlayableOutputHandle&,UnityEngine.Playables.PlayableHandle&,System.Int32)",
              void, playable_output_set_source_playable,
              (ManagedHandle* self, ManagedHandle* target, int32_t port)) {
    PlayableOutput* o = output_of(self);
    if (!o) return;
    o->source_playable = target ? *target : ManagedHandle{};
    o->source_output_port = port;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableOutputHandle::GetSourceOutputPort()", int32_t,
              playable_output_get_source_output_port, (ManagedHandle* self)) {
    PlayableOutput* o = output_of(self);
    return o ? o->source_output_port : 0;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableOutputHandle::GetSourceOutputPort_Injected(UnityEngine.Playables.PlayableOutputHandle&)",
              int32_t, playable_output_get_source_output_port_injected, (ManagedHandle* self)) {
    return playable_output_get_source_output_port(self);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableOutputHandle::GetWeight()", float, playable_output_get_weight,
              (ManagedHandle* self)) {
    PlayableOutput* o = output_of(self);
    return o ? o->weight : 0.0f;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableOutputHandle::GetWeight_Injected(UnityEngine.Playables.PlayableOutputHandle&)",
              float, playable_output_get_weight_injected, (ManagedHandle* self)) {
    return playable_output_get_weight(self);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableOutputHandle::SetWeight(System.Single)", void, playable_output_set_weight,
              (ManagedHandle* self, float weight)) {
    if (PlayableOutput* o = output_of(self)) o->weight = weight;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableOutputHandle::SetWeight_Injected(UnityEngine.Playables.PlayableOutputHandle&,System.Single)",
              void, playable_output_set_weight_injected, (ManagedHandle* self, float weight)) {
    playable_output_set_weight(self, weight);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableOutputHandle::GetReferenceObject_Injected(UnityEngine.Playables.PlayableOutputHandle&)",
              intptr_t, playable_output_get_reference_object_injected, (ManagedHandle* self)) {
    static const bool direct = playable_output_getter_returns_wrapper("GetReferenceObject_Injected", 1);
    PlayableOutput* o = output_of(self);
    Object* native = (o && o->reference_object_id) ? find_object(o->reference_object_id) : nullptr;
    return return_playable_output_object(native, direct);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableOutputHandle::SetReferenceObject_Injected(UnityEngine.Playables.PlayableOutputHandle&,System.IntPtr)",
              void, playable_output_set_reference_object_ptr, (ManagedHandle* self, intptr_t obj_ptr)) {
    if (PlayableOutput* o = output_of(self)) {
        Object* native = object_from_ptr(obj_ptr);
        o->reference_object_id = native ? native->instance_id : 0;
    }
}

RADICAL_ICALL("UnityEngine.Playables.PlayableOutputHandle::SetReferenceObject_Injected(UnityEngine.Playables.PlayableOutputHandle&,UnityEngine.Object)",
              void, playable_output_set_reference_object, (ManagedHandle* self, Il2CppObject* obj)) {
    playable_output_set_reference_object_ptr(self, managed::cached_ptr(obj));
}

RADICAL_ICALL("UnityEngine.Playables.PlayableOutputHandle::GetUserData_Injected(UnityEngine.Playables.PlayableOutputHandle&)",
              intptr_t, playable_output_get_user_data_injected, (ManagedHandle* self)) {
    static const bool direct = playable_output_getter_returns_wrapper("GetUserData_Injected", 1);
    PlayableOutput* o = output_of(self);
    Object* native = (o && o->user_data_id) ? find_object(o->user_data_id) : nullptr;
    return return_playable_output_object(native, direct);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableOutputHandle::SetUserData(UnityEngine.Object)", void,
              playable_output_set_user_data, (ManagedHandle* self, Il2CppObject* obj)) {
    if (PlayableOutput* o = output_of(self)) {
        Object* native = object_from_ptr(managed::cached_ptr(obj));
        o->user_data_id = native ? native->instance_id : 0;
    }
}

RADICAL_ICALL("UnityEngine.Playables.PlayableOutputHandle::SetUserData_Injected(UnityEngine.Playables.PlayableOutputHandle&,UnityEngine.Object)",
              void, playable_output_set_user_data_injected, (ManagedHandle* self, Il2CppObject* obj)) {
    playable_output_set_user_data(self, obj);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableOutputHandle::AddNotificationReceiver(UnityEngine.Playables.INotificationReceiver)",
              void, playable_output_add_notification_receiver, (ManagedHandle* self, Il2CppObject* receiver)) {
    PlayableOutput* o = output_of(self);
    if (!o || !receiver) return;
    for (const ManagedRef& existing : o->receivers) {
        if (existing.get() == receiver) return;
    }
    ManagedRef ref;
    ref.set(receiver);
    o->receivers.push_back(std::move(ref));
}

RADICAL_ICALL("UnityEngine.Playables.PlayableOutputHandle::AddNotificationReceiver_Injected(UnityEngine.Playables.PlayableOutputHandle&,UnityEngine.Playables.INotificationReceiver)",
              void, playable_output_add_notification_receiver_injected,
              (ManagedHandle* self, Il2CppObject* receiver)) {
    playable_output_add_notification_receiver(self, receiver);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableOutputHandle::PushNotification_Injected(UnityEngine.Playables.PlayableOutputHandle&,UnityEngine.Playables.PlayableHandle&,UnityEngine.Playables.INotification,System.Object)",
              void, playable_output_push_notification,
              (ManagedHandle* self, ManagedHandle* origin, Il2CppObject* notification, Il2CppObject* context)) {
    PlayableOutput* o = output_of(self);
    if (!o || !notification || !il2cpp::il2cpp_object_get_class || !il2cpp::il2cpp_runtime_invoke) return;
    ManagedHandle orig = origin ? *origin : ManagedHandle{};
    // Snapshot and GC-root receivers in case a notification callback mutates receivers or destroys the graph.
    std::vector<ManagedRef> targets;
    targets.reserve(o->receivers.size());
    for (const ManagedRef& ref : o->receivers) {
        if (Il2CppObject* r = ref.get()) {
            ManagedRef rooted;
            rooted.set(r);
            targets.push_back(std::move(rooted));
        }
    }
    for (const ManagedRef& ref : targets) {
        Il2CppObject* r = ref.get();
        if (!r) continue;
        Il2CppClass* k = il2cpp::il2cpp_object_get_class(r);
        if (!k) continue;
        const MethodInfo* m = find_method_hier(k, "OnNotify", 3);
        if (!m) m = find_method_hier(k, "UnityEngine.Playables.INotificationReceiver.OnNotify", 3);
        if (!m) continue;
        void* args[3] = {&orig, notification, context};
        managed::invoke(m, r, args, "PlayableOutput.PushNotification");
    }
}

// --- UnityEngine.Animations.*Playable* ------------------------------------------------------

RADICAL_ICALL("UnityEngine.Animations.AnimationClipPlayable::CreateHandleInternal_Injected(UnityEngine.Playables.PlayableGraph&,System.IntPtr,UnityEngine.Playables.PlayableHandle&)",
              bool, anim_clip_playable_create_ptr,
              (ManagedHandle* graph, intptr_t clip_ptr, ManagedHandle* handle)) {
    return create_anim_clip_playable_impl(graph, object_cast<AnimationClip>(clip_ptr), handle);
}

RADICAL_ICALL("UnityEngine.Animations.AnimationClipPlayable::CreateHandleInternal_Injected(UnityEngine.Playables.PlayableGraph&,UnityEngine.AnimationClip,UnityEngine.Playables.PlayableHandle&)",
              bool, anim_clip_playable_create,
              (ManagedHandle* graph, Il2CppObject* clip_obj, ManagedHandle* handle)) {
    return create_anim_clip_playable_impl(graph, object_cast<AnimationClip>(managed::cached_ptr(clip_obj)), handle);
}

RADICAL_ICALL("UnityEngine.Animations.AnimationClipPlayable::GetAnimationClipInternal_Injected(UnityEngine.Playables.PlayableHandle&)",
              intptr_t, anim_clip_playable_get_clip_injected, (ManagedHandle* handle)) {
    PlayableNode* n = node_of(handle);
    Object* clip = (n && n->clip_id) ? find_object(n->clip_id) : nullptr;
    return managed::return_object(clip && !clip->destroying ? clip : nullptr);
}

RADICAL_ICALL("UnityEngine.Animations.AnimationClipPlayable::GetAnimationClipInternal(UnityEngine.Playables.PlayableHandle&)",
              Il2CppObject*, anim_clip_playable_get_clip, (ManagedHandle* handle)) {
    PlayableNode* n = node_of(handle);
    Object* clip = (n && n->clip_id) ? find_object(n->clip_id) : nullptr;
    return managed::wrapper_of(clip && !clip->destroying ? clip : nullptr);
}

RADICAL_ICALL("UnityEngine.Animations.AnimationClipPlayable::GetApplyFootIKInternal(UnityEngine.Playables.PlayableHandle&)",
              bool, anim_clip_playable_get_foot_ik, (ManagedHandle* handle)) {
    PlayableNode* n = node_of(handle);
    return n && n->apply_foot_ik;
}

RADICAL_ICALL("UnityEngine.Animations.AnimationClipPlayable::SetApplyFootIKInternal(UnityEngine.Playables.PlayableHandle&,System.Boolean)",
              void, anim_clip_playable_set_foot_ik, (ManagedHandle* handle, bool value)) {
    if (PlayableNode* n = node_of(handle)) n->apply_foot_ik = value;
}

RADICAL_ICALL("UnityEngine.Animations.AnimationClipPlayable::GetLoopTimeInternal(UnityEngine.Playables.PlayableHandle&)",
              bool, anim_clip_playable_get_loop_time, (ManagedHandle* handle)) {
    PlayableNode* n = node_of(handle);
    return n && n->loop_time;
}

RADICAL_ICALL("UnityEngine.Animations.AnimationClipPlayable::SetLoopTimeInternal(UnityEngine.Playables.PlayableHandle&,System.Boolean)",
              void, anim_clip_playable_set_loop_time, (ManagedHandle* handle, bool value)) {
    if (PlayableNode* n = node_of(handle)) n->loop_time = value;
}

RADICAL_ICALL("UnityEngine.Animations.AnimationClipPlayable::GetOverrideLoopTimeInternal(UnityEngine.Playables.PlayableHandle&)",
              bool, anim_clip_playable_get_override_loop_time, (ManagedHandle* handle)) {
    PlayableNode* n = node_of(handle);
    return n && n->override_loop_time;
}

RADICAL_ICALL("UnityEngine.Animations.AnimationClipPlayable::SetOverrideLoopTimeInternal(UnityEngine.Playables.PlayableHandle&,System.Boolean)",
              void, anim_clip_playable_set_override_loop_time, (ManagedHandle* handle, bool value)) {
    if (PlayableNode* n = node_of(handle)) n->override_loop_time = value;
}

RADICAL_ICALL("UnityEngine.Animations.AnimationClipPlayable::GetRemoveStartOffsetInternal(UnityEngine.Playables.PlayableHandle&)",
              bool, anim_clip_playable_get_remove_start_offset, (ManagedHandle* handle)) {
    PlayableNode* n = node_of(handle);
    return n && n->remove_start_offset;
}

RADICAL_ICALL("UnityEngine.Animations.AnimationClipPlayable::SetRemoveStartOffsetInternal(UnityEngine.Playables.PlayableHandle&,System.Boolean)",
              void, anim_clip_playable_set_remove_start_offset, (ManagedHandle* handle, bool value)) {
    if (PlayableNode* n = node_of(handle)) n->remove_start_offset = value;
}

RADICAL_ICALL("UnityEngine.Animations.AnimationMixerPlayable::CreateHandleInternal_Injected(UnityEngine.Playables.PlayableGraph&,System.Boolean,UnityEngine.Playables.PlayableHandle&)",
              bool, anim_mixer_playable_create,
              (ManagedHandle* graph, bool normalize_weights, ManagedHandle* handle)) {
    PlayableNode* n = nullptr;
    if (!create_node(graph, NodeKind::AnimationMixer, handle, &n)) return false;
    n->normalize_weights = normalize_weights;
    return true;
}

RADICAL_ICALL("UnityEngine.Animations.AnimationMixerPlayable::CreateHandleInternal_Injected(UnityEngine.Playables.PlayableGraph&,UnityEngine.Playables.PlayableHandle&)",
              bool, anim_mixer_playable_create_2, (ManagedHandle* graph, ManagedHandle* handle)) {
    return anim_mixer_playable_create(graph, false, handle);
}

RADICAL_ICALL("UnityEngine.Animations.AnimationLayerMixerPlayable::CreateHandleInternal_Injected(UnityEngine.Playables.PlayableGraph&,UnityEngine.Playables.PlayableHandle&)",
              bool, anim_layer_mixer_playable_create, (ManagedHandle* graph, ManagedHandle* handle)) {
    return create_node(graph, NodeKind::AnimationLayerMixer, handle);
}

RADICAL_ICALL("UnityEngine.Animations.AnimationLayerMixerPlayable::SetLayerMaskFromAvatarMaskInternal_Injected(UnityEngine.Playables.PlayableHandle&,System.UInt32,System.IntPtr)",
              void, anim_layer_mixer_set_mask_ptr,
              (ManagedHandle* handle, uint32_t layer_index, intptr_t mask_ptr)) {
    PlayableNode* n = node_of(handle);
    if (!n || layer_index > 1024u) return;
    if (n->layer_masks.size() <= layer_index) n->layer_masks.resize(size_t(layer_index) + 1, 0);
    Object* native = object_from_ptr(mask_ptr);
    n->layer_masks[layer_index] = native ? native->instance_id : 0;
}

RADICAL_ICALL("UnityEngine.Animations.AnimationLayerMixerPlayable::SetLayerMaskFromAvatarMaskInternal(UnityEngine.Playables.PlayableHandle&,System.UInt32,UnityEngine.AvatarMask)",
              void, anim_layer_mixer_set_mask, (ManagedHandle* handle, uint32_t layer_index, Il2CppObject* mask)) {
    anim_layer_mixer_set_mask_ptr(handle, layer_index, managed::cached_ptr(mask));
}

RADICAL_ICALL("UnityEngine.Animations.AnimationLayerMixerPlayable::SetSingleLayerOptimizationInternal(UnityEngine.Playables.PlayableHandle&,System.Boolean)",
              void, anim_layer_mixer_set_single_layer_opt, (ManagedHandle* handle, bool value)) {
    if (PlayableNode* n = node_of(handle)) n->single_layer_optimization = value;
}

RADICAL_ICALL("UnityEngine.Animations.AnimationMotionXToDeltaPlayable::CreateHandleInternal_Injected(UnityEngine.Playables.PlayableGraph&,UnityEngine.Playables.PlayableHandle&)",
              bool, anim_motion_x_to_delta_create, (ManagedHandle* graph, ManagedHandle* handle)) {
    return create_node(graph, NodeKind::AnimationMotionXToDelta, handle);
}

RADICAL_ICALL("UnityEngine.Animations.AnimationMotionXToDeltaPlayable::SetAbsoluteMotionInternal(UnityEngine.Playables.PlayableHandle&,System.Boolean)",
              void, anim_motion_x_to_delta_set_absolute, (ManagedHandle* handle, bool value)) {
    if (PlayableNode* n = node_of(handle)) n->absolute_motion = value;
}

RADICAL_ICALL("UnityEngine.Animations.AnimationOffsetPlayable::CreateHandleInternal_Injected(UnityEngine.Playables.PlayableGraph&,UnityEngine.Vector3&,UnityEngine.Quaternion&,UnityEngine.Playables.PlayableHandle&)",
              bool, anim_offset_playable_create,
              (ManagedHandle* graph, Vector3* position, Quaternion* rotation, ManagedHandle* handle)) {
    PlayableNode* n = nullptr;
    if (!create_node(graph, NodeKind::AnimationOffset, handle, &n)) return false;
    if (position) n->offset_pos = *position;
    if (rotation) n->offset_rot = *rotation;
    return true;
}

RADICAL_ICALL("UnityEngine.Animations.AnimationRemoveScalePlayable::CreateHandleInternal_Injected(UnityEngine.Playables.PlayableGraph&,UnityEngine.Playables.PlayableHandle&)",
              bool, anim_remove_scale_playable_create, (ManagedHandle* graph, ManagedHandle* handle)) {
    return create_node(graph, NodeKind::AnimationRemoveScale, handle);
}

RADICAL_ICALL("UnityEngine.Animations.AnimationPlayableExtensions::SetAnimatedPropertiesInternal_Injected(UnityEngine.Playables.PlayableHandle&,System.IntPtr)",
              void, anim_playable_ext_set_animated_props_ptr, (ManagedHandle* handle, intptr_t clip_ptr)) {
    if (PlayableNode* n = node_of(handle)) {
        Object* clip = object_from_ptr(clip_ptr);
        n->animated_properties_clip_id = clip ? clip->instance_id : 0;
    }
}

RADICAL_ICALL("UnityEngine.Animations.AnimationPlayableExtensions::SetAnimatedPropertiesInternal(UnityEngine.Playables.PlayableHandle&,UnityEngine.AnimationClip)",
              void, anim_playable_ext_set_animated_props, (ManagedHandle* handle, Il2CppObject* clip_obj)) {
    anim_playable_ext_set_animated_props_ptr(handle, managed::cached_ptr(clip_obj));
}

RADICAL_ICALL("UnityEngine.Animations.AnimationPlayableGraphExtensions::InternalCreateAnimationOutput_Injected(UnityEngine.Playables.PlayableGraph&,UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Playables.PlayableOutputHandle&)",
              bool, anim_playable_graph_create_output_span,
              (ManagedHandle* graph, managed::ManagedSpanWrapper* name, ManagedHandle* handle)) {
    return create_output_span(graph, OutputKind::Animation, name, handle);
}

RADICAL_ICALL("UnityEngine.Animations.AnimationPlayableGraphExtensions::InternalCreateAnimationOutput(UnityEngine.Playables.PlayableGraph&,System.String,UnityEngine.Playables.PlayableOutputHandle&)",
              bool, anim_playable_graph_create_output,
              (ManagedHandle* graph, Il2CppString* name, ManagedHandle* handle)) {
    return create_output(graph, OutputKind::Animation, name, handle);
}

RADICAL_ICALL("UnityEngine.Animations.AnimationPlayableOutput::InternalSetTarget_Injected(UnityEngine.Playables.PlayableOutputHandle&,System.IntPtr)",
              void, anim_playable_output_set_target_ptr, (ManagedHandle* handle, intptr_t target_ptr)) {
    if (PlayableOutput* o = output_of(handle)) {
        auto* a = object_cast<Animator>(target_ptr);
        o->target_animator_id = a ? a->instance_id : 0;
    }
}

RADICAL_ICALL("UnityEngine.Animations.AnimationPlayableOutput::InternalSetTarget(UnityEngine.Playables.PlayableOutputHandle&,UnityEngine.Animator)",
              void, anim_playable_output_set_target, (ManagedHandle* handle, Il2CppObject* target)) {
    anim_playable_output_set_target_ptr(handle, managed::cached_ptr(target));
}

RADICAL_ICALL("UnityEngine.Animations.AnimationPlayableOutput::InternalGetTarget_Injected(UnityEngine.Playables.PlayableOutputHandle&)",
              intptr_t, anim_playable_output_get_target_injected, (ManagedHandle* handle)) {
    PlayableOutput* o = output_of(handle);
    Object* a = (o && o->target_animator_id) ? find_object(o->target_animator_id) : nullptr;
    return managed::return_object(a && !a->destroying ? a : nullptr);
}

RADICAL_ICALL("UnityEngine.Animations.AnimationPlayableOutput::InternalGetTarget(UnityEngine.Playables.PlayableOutputHandle&)",
              Il2CppObject*, anim_playable_output_get_target, (ManagedHandle* handle)) {
    PlayableOutput* o = output_of(handle);
    Object* a = (o && o->target_animator_id) ? find_object(o->target_animator_id) : nullptr;
    return managed::wrapper_of(a && !a->destroying ? a : nullptr);
}

// --- UnityEngine.Audio.*Playable* -----------------------------------------------------------

RADICAL_ICALL("UnityEngine.Audio.AudioPlayableGraphExtensions::InternalCreateAudioOutput_Injected(UnityEngine.Playables.PlayableGraph&,UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Playables.PlayableOutputHandle&)",
              bool, audio_playable_graph_create_output_span,
              (ManagedHandle* graph, managed::ManagedSpanWrapper* name, ManagedHandle* handle)) {
    return create_output_span(graph, OutputKind::Audio, name, handle);
}

RADICAL_ICALL("UnityEngine.Audio.AudioPlayableGraphExtensions::InternalCreateAudioOutput(UnityEngine.Playables.PlayableGraph&,System.String,UnityEngine.Playables.PlayableOutputHandle&)",
              bool, audio_playable_graph_create_output,
              (ManagedHandle* graph, Il2CppString* name, ManagedHandle* handle)) {
    return create_output(graph, OutputKind::Audio, name, handle);
}

RADICAL_ICALL("UnityEngine.Audio.AudioPlayableOutput::InternalSetTarget_Injected(UnityEngine.Playables.PlayableOutputHandle&,System.IntPtr)",
              void, audio_playable_output_set_target_ptr, (ManagedHandle* handle, intptr_t target_ptr)) {
    if (PlayableOutput* o = output_of(handle)) {
        auto* s = object_cast<audio::AudioSourceComponent>(target_ptr);
        o->target_audio_source_id = s ? s->instance_id : 0;
    }
}

RADICAL_ICALL("UnityEngine.Audio.AudioPlayableOutput::InternalSetTarget(UnityEngine.Playables.PlayableOutputHandle&,UnityEngine.AudioSource)",
              void, audio_playable_output_set_target, (ManagedHandle* handle, Il2CppObject* target)) {
    audio_playable_output_set_target_ptr(handle, managed::cached_ptr(target));
}

RADICAL_ICALL("UnityEngine.Audio.AudioPlayableOutput::InternalGetTarget_Injected(UnityEngine.Playables.PlayableOutputHandle&)",
              intptr_t, audio_playable_output_get_target_injected, (ManagedHandle* handle)) {
    PlayableOutput* o = output_of(handle);
    Object* s = (o && o->target_audio_source_id) ? find_object(o->target_audio_source_id) : nullptr;
    return managed::return_object(s && !s->destroying ? s : nullptr);
}

RADICAL_ICALL("UnityEngine.Audio.AudioPlayableOutput::InternalGetTarget(UnityEngine.Playables.PlayableOutputHandle&)",
              Il2CppObject*, audio_playable_output_get_target, (ManagedHandle* handle)) {
    PlayableOutput* o = output_of(handle);
    Object* s = (o && o->target_audio_source_id) ? find_object(o->target_audio_source_id) : nullptr;
    return managed::wrapper_of(s && !s->destroying ? s : nullptr);
}

RADICAL_ICALL("UnityEngine.Audio.AudioPlayableOutput::InternalSetEvaluateOnSeek(UnityEngine.Playables.PlayableOutputHandle&,System.Boolean)",
              void, audio_playable_output_set_eval_on_seek, (ManagedHandle* handle, bool value)) {
    if (PlayableOutput* o = output_of(handle)) o->evaluate_on_seek = value;
}

RADICAL_ICALL("UnityEngine.Audio.AudioPlayableOutput::InternalGetEvaluateOnSeek(UnityEngine.Playables.PlayableOutputHandle&)",
              bool, audio_playable_output_get_eval_on_seek, (ManagedHandle* handle)) {
    PlayableOutput* o = output_of(handle);
    return o && o->evaluate_on_seek;
}

RADICAL_ICALL("UnityEngine.Audio.AudioMixerPlayable::CreateAudioMixerPlayableInternal(UnityEngine.Playables.PlayableGraph&,System.Boolean,UnityEngine.Playables.PlayableHandle&)",
              bool, audio_mixer_playable_create,
              (ManagedHandle* graph, bool normalize_input_volumes, ManagedHandle* handle)) {
    PlayableNode* n = nullptr;
    if (!create_node(graph, NodeKind::AudioMixer, handle, &n)) return false;
    n->audio_normalize_volumes = normalize_input_volumes;
    return true;
}

RADICAL_ICALL("UnityEngine.Audio.AudioMixerPlayable::CreateAudioMixerPlayableInternal_Injected(UnityEngine.Playables.PlayableGraph&,System.Boolean,UnityEngine.Playables.PlayableHandle&)",
              bool, audio_mixer_playable_create_injected,
              (ManagedHandle* graph, bool normalize_input_volumes, ManagedHandle* handle)) {
    return audio_mixer_playable_create(graph, normalize_input_volumes, handle);
}

RADICAL_ICALL("UnityEngine.Audio.AudioClipPlayable::InternalCreateAudioClipPlayable_Injected(UnityEngine.Playables.PlayableGraph&,System.IntPtr,System.Boolean,UnityEngine.Playables.PlayableHandle&)",
              bool, audio_clip_playable_create_ptr,
              (ManagedHandle* graph, intptr_t clip_ptr, bool looping, ManagedHandle* handle)) {
    return create_audio_clip_playable_impl(graph, object_cast<AudioClip>(clip_ptr), looping, handle);
}

RADICAL_ICALL("UnityEngine.Audio.AudioClipPlayable::InternalCreateAudioClipPlayable(UnityEngine.Playables.PlayableGraph&,UnityEngine.AudioClip,System.Boolean,UnityEngine.Playables.PlayableHandle&)",
              bool, audio_clip_playable_create,
              (ManagedHandle* graph, Il2CppObject* clip_obj, bool looping, ManagedHandle* handle)) {
    return create_audio_clip_playable_impl(graph, object_cast<AudioClip>(managed::cached_ptr(clip_obj)), looping,
                                           handle);
}

RADICAL_ICALL("UnityEngine.Audio.AudioClipPlayable::ValidateType(UnityEngine.Playables.PlayableHandle&)", bool,
              audio_clip_playable_validate_type, (ManagedHandle* handle)) {
    PlayableNode* n = node_of(handle);
    return n && n->kind == NodeKind::AudioClip;
}

RADICAL_ICALL("UnityEngine.Audio.AudioClipPlayable::GetClipInternal_Injected(UnityEngine.Playables.PlayableHandle&)",
              intptr_t, audio_clip_playable_get_clip_ptr, (ManagedHandle* handle)) {
    return managed::return_object(get_audio_clip_impl(handle));
}

RADICAL_ICALL("UnityEngine.Audio.AudioClipPlayable::GetClipInternal(UnityEngine.Playables.PlayableHandle&)",
              Il2CppObject*, audio_clip_playable_get_clip, (ManagedHandle* handle)) {
    return managed::wrapper_of(get_audio_clip_impl(handle));
}

RADICAL_ICALL("UnityEngine.Audio.AudioClipPlayable::SetClipInternal_Injected(UnityEngine.Playables.PlayableHandle&,System.IntPtr)",
              void, audio_clip_playable_set_clip_ptr, (ManagedHandle* handle, intptr_t clip_ptr)) {
    set_audio_clip_impl(handle, object_cast<AudioClip>(clip_ptr));
}

RADICAL_ICALL("UnityEngine.Audio.AudioClipPlayable::SetClipInternal(UnityEngine.Playables.PlayableHandle&,UnityEngine.AudioClip)",
              void, audio_clip_playable_set_clip, (ManagedHandle* handle, Il2CppObject* clip_obj)) {
    set_audio_clip_impl(handle, object_cast<AudioClip>(managed::cached_ptr(clip_obj)));
}

RADICAL_ICALL("UnityEngine.Audio.AudioClipPlayable::GetLoopedInternal(UnityEngine.Playables.PlayableHandle&)", bool,
              audio_clip_playable_get_looped, (ManagedHandle* handle)) {
    PlayableNode* n = node_of(handle);
    return n && n->audio_looped;
}

RADICAL_ICALL("UnityEngine.Audio.AudioClipPlayable::SetLoopedInternal(UnityEngine.Playables.PlayableHandle&,System.Boolean)",
              void, audio_clip_playable_set_looped, (ManagedHandle* handle, bool looped)) {
    if (PlayableNode* n = node_of(handle)) {
        n->audio_looped = looped;
        n->loop_time = looped;
    }
}

RADICAL_ICALL("UnityEngine.Audio.AudioClipPlayable::GetVolumeInternal(UnityEngine.Playables.PlayableHandle&)", float,
              audio_clip_playable_get_volume, (ManagedHandle* handle)) {
    PlayableNode* n = node_of(handle);
    return n ? n->audio_volume : 0.0f;
}

RADICAL_ICALL("UnityEngine.Audio.AudioClipPlayable::SetVolumeInternal(UnityEngine.Playables.PlayableHandle&,System.Single)",
              void, audio_clip_playable_set_volume, (ManagedHandle* handle, float volume)) {
    if (PlayableNode* n = node_of(handle)) n->audio_volume = volume;
}

RADICAL_ICALL("UnityEngine.Audio.AudioClipPlayable::GetStereoPanInternal(UnityEngine.Playables.PlayableHandle&)", float,
              audio_clip_playable_get_stereo_pan, (ManagedHandle* handle)) {
    PlayableNode* n = node_of(handle);
    return n ? n->audio_stereo_pan : 0.0f;
}

RADICAL_ICALL("UnityEngine.Audio.AudioClipPlayable::SetStereoPanInternal(UnityEngine.Playables.PlayableHandle&,System.Single)",
              void, audio_clip_playable_set_stereo_pan, (ManagedHandle* handle, float stereo_pan)) {
    if (PlayableNode* n = node_of(handle)) n->audio_stereo_pan = stereo_pan;
}

RADICAL_ICALL("UnityEngine.Audio.AudioClipPlayable::GetSpatialBlendInternal(UnityEngine.Playables.PlayableHandle&)",
              float, audio_clip_playable_get_spatial_blend, (ManagedHandle* handle)) {
    PlayableNode* n = node_of(handle);
    return n ? n->audio_spatial_blend : 0.0f;
}

RADICAL_ICALL("UnityEngine.Audio.AudioClipPlayable::SetSpatialBlendInternal(UnityEngine.Playables.PlayableHandle&,System.Single)",
              void, audio_clip_playable_set_spatial_blend, (ManagedHandle* handle, float spatial_blend)) {
    if (PlayableNode* n = node_of(handle)) n->audio_spatial_blend = spatial_blend;
}

RADICAL_ICALL("UnityEngine.Audio.AudioClipPlayable::GetStartDelayInternal(UnityEngine.Playables.PlayableHandle&)",
              double, audio_clip_playable_get_start_delay, (ManagedHandle* handle)) {
    PlayableNode* n = node_of(handle);
    return n ? n->audio_start_delay : 0.0;
}

RADICAL_ICALL("UnityEngine.Audio.AudioClipPlayable::SetStartDelayInternal(UnityEngine.Playables.PlayableHandle&,System.Double)",
              void, audio_clip_playable_set_start_delay, (ManagedHandle* handle, double start_delay)) {
    if (PlayableNode* n = node_of(handle)) n->audio_start_delay = start_delay;
}

RADICAL_ICALL("UnityEngine.Audio.AudioClipPlayable::GetPauseDelayInternal(UnityEngine.Playables.PlayableHandle&)",
              double, audio_clip_playable_get_pause_delay, (ManagedHandle* handle)) {
    PlayableNode* n = node_of(handle);
    return n ? n->audio_pause_delay : 0.0;
}

RADICAL_ICALL("UnityEngine.Audio.AudioClipPlayable::SetPauseDelayInternal(UnityEngine.Playables.PlayableHandle&,System.Double)",
              void, audio_clip_playable_set_pause_delay, (ManagedHandle* handle, double pause_delay)) {
    if (PlayableNode* n = node_of(handle)) n->audio_pause_delay = pause_delay;
}

RADICAL_ICALL("UnityEngine.Audio.AudioClipPlayable::GetIsChannelPlayingInternal(UnityEngine.Playables.PlayableHandle&)",
              bool, audio_clip_playable_is_channel_playing, (ManagedHandle* handle)) {
    PlayableNode* n = node_of(handle);
    if (!n || !n->audio_voice_playing || !n->audio_voice) return false;
    if (audio::started()) {
        if (audio::Mixer* m = audio::mixer()) return m->is_playing(*n->audio_voice);
    }
    return false;
}

RADICAL_ICALL("UnityEngine.Audio.AudioClipPlayable::GetClipPositionSecInternal(UnityEngine.Playables.PlayableHandle&)",
              float, audio_clip_playable_get_clip_position_sec, (ManagedHandle* handle)) {
    PlayableNode* n = node_of(handle);
    if (!n) return 0.0f;
    if (n->audio_voice_playing && n->audio_voice && n->audio_voice->active && audio::started()) {
        if (audio::Mixer* m = audio::mixer()) {
            const int rate = (n->audio_voice->clip && n->audio_voice->clip->rate() > 0)
                                 ? n->audio_voice->clip->rate()
                                 : m->rate();
            if (rate > 0) return float(double(m->position(*n->audio_voice)) / double(rate));
        }
    }
    return float(std::max(0.0, n->time));
}

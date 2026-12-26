// UnityEngine.Playables (PlayableGraph / PlayableHandle / PlayableOutputHandle),
// UnityEngine.Animations.*Playable*, and AudioPlayableOutput bindings for Unity 6 and Unity 2020.
//
// Radical plays a PlayableDirector's timeline itself (player/director.cpp), while also allowing Unity.Timeline and
// game scripts to build playable graphs (nodes, inputs, weights, script instances, animation playables, outputs,
// and notification receivers) on a valid director graph.
//
// Handle encoding (32-bit and 64-bit safe, never collides with Object::instance_id):
// - A PlayableDirector's graph and root playable use {intptr_t(pd->instance_id), pd->graph_version}.
// - Created PlayableHandle nodes use {kNodeHandleBase + slot, node.version}.
// - Created PlayableOutputHandle outputs use {kOutputHandleBase + slot, output.version}.
// All structs are {IntPtr m_Handle; UInt32 m_Version}; both Unity 6 instance icalls and Unity 2020 static
// *_Injected(ref Handle, ...) icalls receive the struct's address as their first argument.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "animation/objects.h"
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

// Handle spaces disjoint from Object::instance_id on both 32-bit (Vita) and 64-bit (PC).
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

enum class NodeKind : uint8_t {
    Generic = 0,
    AnimationClip,
    AnimationMixer,
    AnimationLayerMixer,
    AnimationMotionXToDelta,
    AnimationOffset,
    AnimationRemoveScale,
};

enum class OutputKind : uint8_t {
    Script = 0,
    Animation,
    Audio,
};

struct PlayableNode {
    bool alive = false;
    GraphKey graph{};
    uint32_t version = 0;
    NodeKind kind = NodeKind::Generic;
    double time = 0.0;
    double duration = std::numeric_limits<double>::infinity();
    double speed = 1.0;
    int32_t play_state = 1;  // 0 Paused, 1 Playing
    int32_t wrap_mode = 0;   // 0 Hold, 1 Loop, 2 None
    int32_t traversal_mode = 0;
    bool done = false;
    bool propagate_set_time = true;

    // Animation playable properties.
    int32_t clip_id = 0;
    bool normalize_weights = false;
    bool apply_foot_ik = false;
    bool loop_time = false;
    bool override_loop_time = false;
    bool remove_start_offset = true;
    bool absolute_motion = false;
    Vector3 offset_pos{0, 0, 0};
    Quaternion offset_rot{0, 0, 0, 1};
    std::vector<int32_t> layer_masks;

    std::vector<InputPort> inputs;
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
    bool evaluate_on_seek = true;
    std::vector<ManagedRef> receivers;
};

struct GraphState {
    std::vector<uint32_t> node_slots;
    std::vector<uint32_t> output_slots;
    std::vector<InputPort> root_inputs;
};

struct PlayableRegistry {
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

bool graph_live(const GraphKey& key) {
    return key.handle != 0 && player::director_of_graph(PlayableGraphHandle{key.handle, key.version}) != nullptr;
}

void release_node_slot(PlayableRegistry& r, uint32_t slot) {
    if (slot >= r.nodes.size() || !r.nodes[slot].alive) return;
    r.nodes[slot].alive = false;
    r.nodes[slot].script_instance.reset();
    r.nodes[slot].inputs.clear();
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
    PlayableDirector* pd = h ? player::director_of_graph(PlayableGraphHandle{h->handle, h->version}) : nullptr;
    if (!pd && h && h->handle) once(std::string(api) + " on a stopped or destroyed graph: Unity throws; ignored");
    return pd;
}

bool is_node_handle(const ManagedHandle* h) {
    return h && h->handle >= kNodeHandleBase && h->handle <= kNodeHandleLimit;
}

bool is_output_handle(const ManagedHandle* h) {
    return h && h->handle >= kOutputHandleBase && h->handle <= kOutputHandleLimit;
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
    if (h && graph_live({h->handle, h->version})) return &registry().graphs[{h->handle, h->version}].root_inputs;
    return nullptr;
}

const std::vector<InputPort>* inputs_of_const(const ManagedHandle* h) {
    if (PlayableNode* n = node_of(h)) return &n->inputs;
    if (h && graph_live({h->handle, h->version})) {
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
    r.graphs[n.graph].node_slots.push_back(slot);
    if (out) *out = {kNodeHandleBase + intptr_t(slot), ver};
    if (out_node) *out_node = &n;
    return true;
}

bool create_output(const ManagedHandle* graph, OutputKind kind, Il2CppString* name, ManagedHandle* out) {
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
    o.name = managed::to_utf8(name);
    r.graphs[o.graph].output_slots.push_back(slot);
    if (out) *out = {kOutputHandleBase + intptr_t(slot), ver};
    return true;
}

Il2CppObject* reflection_type_of(Il2CppClass* klass) {
    if (!klass || !il2cpp::il2cpp_class_get_type || !il2cpp::il2cpp_type_get_object) return nullptr;
    const Il2CppType* t = il2cpp::il2cpp_class_get_type(klass);
    return t ? il2cpp::il2cpp_type_get_object(t) : nullptr;
}

bool root_done(const PlayableDirector* pd) {
    return pd->duration > 0.0 && pd->wrap_mode != 1 && pd->time >= pd->duration;
}

bool node_done(const PlayableNode* n) {
    if (!n) return false;
    if (n->done) return true;
    return std::isfinite(n->duration) && n->duration > 0.0 && n->wrap_mode != 1 && n->time >= n->duration;
}

void set_node_time_recursive(PlayableNode* n, double value, int depth) {
    if (!n || depth > 64) return;
    n->time = value;
    if (!n->propagate_set_time) return;
    for (const InputPort& p : n->inputs) {
        if (PlayableNode* child = node_of(&p.source)) set_node_time_recursive(child, value, depth + 1);
    }
}

const MethodInfo* find_method_hier(Il2CppClass* k, const char* name, int argc) {
    for (; k; k = il2cpp::il2cpp_class_get_parent ? il2cpp::il2cpp_class_get_parent(k) : nullptr) {
        if (const MethodInfo* m = il2cpp::il2cpp_class_get_method_from_name(k, name, argc)) return m;
    }
    return nullptr;
}

}  // namespace

// --- PlayableDirector.playableGraph ---------------------------------------------------------

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::GetGraphHandle_Injected(System.IntPtr,UnityEngine.Playables.PlayableGraph&)",
              void, director_get_graph_handle, (intptr_t self, ManagedHandle* ret)) {
    store(ret, player::director_graph(object_cast<PlayableDirector>(self)));
}

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::GetGraphHandle_Injected(UnityEngine.Playables.PlayableGraph&)",
              void, director_get_graph_handle_direct, (Il2CppObject* self, ManagedHandle* ret)) {
    director_get_graph_handle(managed::cached_ptr(self), ret);
}

// --- PlayableGraph --------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::IsValid()", bool, playable_graph_is_valid, (ManagedHandle* self)) {
    return self && player::director_of_graph(PlayableGraphHandle{self->handle, self->version}) != nullptr;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::IsValid_Injected(UnityEngine.Playables.PlayableGraph&)", bool,
              playable_graph_is_valid_injected, (ManagedHandle* self)) {
    return playable_graph_is_valid(self);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::IsPlaying()", bool, playable_graph_is_playing,
              (ManagedHandle* self)) {
    PlayableDirector* pd = director_of(self, "PlayableGraph.IsPlaying");
    return pd && pd->play_state == 1;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::IsDone()", bool, playable_graph_is_done, (ManagedHandle* self)) {
    PlayableDirector* pd = director_of(self, "PlayableGraph.IsDone");
    return pd && root_done(pd);
}

// Advances the timeline by dt, whatever its update mode: how a Manual director moves.
RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::Evaluate(System.Single)", void, playable_graph_evaluate,
              (ManagedHandle* self, float dt)) {
    if (PlayableDirector* pd = director_of(self, "PlayableGraph.Evaluate")) player::director_advance(pd, double(dt));
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::GetTimeUpdateMode()", int32_t, playable_graph_get_update_mode,
              (ManagedHandle* self)) {
    PlayableDirector* pd = director_of(self, "PlayableGraph.GetTimeUpdateMode");
    return pd ? pd->update_mode : 1;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::SetTimeUpdateMode(UnityEngine.Playables.DirectorUpdateMode)", void,
              playable_graph_set_update_mode, (ManagedHandle* self, int32_t mode)) {
    if (PlayableDirector* pd = director_of(self, "PlayableGraph.SetTimeUpdateMode")) pd->update_mode = mode;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::GetPlayableCount()", int32_t, playable_graph_playable_count,
              (ManagedHandle* self)) {
    if (!director_of(self, "PlayableGraph.GetPlayableCount")) return 0;
    auto& r = registry();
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
    return director_of(self, "PlayableGraph.GetRootPlayableCount") ? 1 : 0;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::GetOutputCount()", int32_t, playable_graph_output_count,
              (ManagedHandle* self)) {
    if (!director_of(self, "PlayableGraph.GetOutputCount")) return 0;
    auto& r = registry();
    auto it = r.graphs.find({self->handle, self->version});
    return it != r.graphs.end() ? int32_t(it->second.output_slots.size()) : 0;
}

// The timeline is the one root playable; any other index is a null handle.
RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::GetRootPlayableInternal_Injected(UnityEngine.Playables.PlayableGraph&,System.Int32,UnityEngine.Playables.PlayableHandle&)",
              void, playable_graph_get_root, (ManagedHandle* self, int32_t index, ManagedHandle* ret)) {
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
    InputPort& port = (*dst_inputs)[size_t(destination_input_port)];
    port.source = *source;
    port.source_output_port = source_output_port;
    return true;
}

// --- PlayableHandle (director root or created graph node) -----------------------------------

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::IsNull()", bool, playable_handle_is_null, (ManagedHandle* self)) {
    return !self || !self->handle;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::IsValid()", bool, playable_handle_is_valid,
              (ManagedHandle* self)) {
    if (!self || !self->handle) return false;
    if (node_of(self)) return true;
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

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetPlayableType_Injected(UnityEngine.Playables.PlayableHandle&)",
              Il2CppObject*, playable_handle_get_type, (ManagedHandle* self)) {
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

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetScriptInstance_Injected(UnityEngine.Playables.PlayableHandle&)",
              Il2CppObject*, playable_handle_get_script_instance, (ManagedHandle* self)) {
    if (PlayableNode* n = node_of(self)) return n->script_instance.get();
    return nullptr;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::SetScriptInstance_Injected(UnityEngine.Playables.PlayableHandle&,System.Object)",
              void, playable_handle_set_script_instance, (ManagedHandle* self, Il2CppObject* script_instance)) {
    if (PlayableNode* n = node_of(self)) n->script_instance.set(script_instance);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetSpeed()", double, playable_handle_get_speed,
              (ManagedHandle* self)) {
    if (PlayableNode* n = node_of(self)) return n->speed;
    PlayableDirector* pd = director_of(self, "PlayableHandle.GetSpeed");
    return pd ? pd->root_speed : 0.0;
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

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::SetDuration_Injected(UnityEngine.Playables.PlayableHandle&,System.Double)",
              void, playable_handle_set_duration_injected, (ManagedHandle* self, double value)) {
    if (PlayableNode* n = node_of(self)) {
        n->duration = value;
        return;
    }
    if (PlayableDirector* pd = director_of(self, "PlayableHandle.SetDuration")) pd->duration = value;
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

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::SetTimeWrapMode_Injected(UnityEngine.Playables.PlayableHandle&,UnityEngine.Playables.DirectorWrapMode)",
              void, playable_handle_set_wrap_mode_injected, (ManagedHandle* self, int32_t mode)) {
    if (PlayableNode* n = node_of(self)) {
        n->wrap_mode = mode;
        return;
    }
    if (PlayableDirector* pd = director_of(self, "PlayableHandle.SetTimeWrapMode")) pd->wrap_mode = mode;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::SetPropagateSetTime_Injected(UnityEngine.Playables.PlayableHandle&,System.Boolean)",
              void, playable_handle_set_propagate_set_time, (ManagedHandle* self, bool value)) {
    if (PlayableNode* n = node_of(self)) n->propagate_set_time = value;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::SetTraversalMode_Injected(UnityEngine.Playables.PlayableHandle&,UnityEngine.Playables.PlayableTraversalMode)",
              void, playable_handle_set_traversal_mode, (ManagedHandle* self, int32_t mode)) {
    if (PlayableNode* n = node_of(self)) n->traversal_mode = mode;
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

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::SetInputCount_Injected(UnityEngine.Playables.PlayableHandle&,System.Int32)",
              void, playable_handle_set_input_count, (ManagedHandle* self, int32_t value)) {
    if (value < 0) value = 0;
    if (auto* in = inputs_of(self)) in->resize(size_t(value));
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetInputHandle_Injected(UnityEngine.Playables.PlayableHandle&,System.Int32,UnityEngine.Playables.PlayableHandle&)",
              void, playable_handle_get_input_handle, (ManagedHandle* self, int32_t index, ManagedHandle* ret)) {
    clear_handle(ret);
    const auto* in = inputs_of_const(self);
    if (!in || index < 0 || size_t(index) >= in->size()) return;
    if (ret) *ret = (*in)[size_t(index)].source;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetInputWeightFromIndex_Injected(UnityEngine.Playables.PlayableHandle&,System.Int32)",
              float, playable_handle_get_input_weight_index, (ManagedHandle* self, int32_t index)) {
    const auto* in = inputs_of_const(self);
    if (!in || index < 0 || size_t(index) >= in->size()) return 0.0f;
    return (*in)[size_t(index)].weight;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::SetInputWeightFromIndex_Injected(UnityEngine.Playables.PlayableHandle&,System.Int32,System.Single)",
              void, playable_handle_set_input_weight_index, (ManagedHandle* self, int32_t index, float weight)) {
    auto* in = inputs_of(self);
    if (!in || index < 0 || size_t(index) >= in->size()) return;
    (*in)[size_t(index)].weight = weight;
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
    if (node_of(self)) return 1;
    if (director_of(self, "PlayableHandle.GetOutputCount"))
        once("PlayableHandle.GetOutputCount: a director's root has no playable outputs here");
    return 0;
}

// --- PlayableOutputHandle -------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Playables.PlayableOutputHandle::IsValid_Injected(UnityEngine.Playables.PlayableOutputHandle&)",
              bool, playable_output_is_valid, (ManagedHandle* self)) {
    return output_of(self) != nullptr;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableOutputHandle::GetPlayableOutputType_Injected(UnityEngine.Playables.PlayableOutputHandle&)",
              Il2CppObject*, playable_output_get_type, (ManagedHandle* self)) {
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

RADICAL_ICALL("UnityEngine.Playables.PlayableOutputHandle::GetSourceOutputPort_Injected(UnityEngine.Playables.PlayableOutputHandle&)",
              int32_t, playable_output_get_source_output_port, (ManagedHandle* self)) {
    PlayableOutput* o = output_of(self);
    return o ? o->source_output_port : 0;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableOutputHandle::SetWeight_Injected(UnityEngine.Playables.PlayableOutputHandle&,System.Single)",
              void, playable_output_set_weight, (ManagedHandle* self, float weight)) {
    if (PlayableOutput* o = output_of(self)) o->weight = weight;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableOutputHandle::SetReferenceObject_Injected(UnityEngine.Playables.PlayableOutputHandle&,UnityEngine.Object)",
              void, playable_output_set_reference_object, (ManagedHandle* self, Il2CppObject* obj)) {
    if (PlayableOutput* o = output_of(self)) {
        Object* native = object_from_ptr(managed::cached_ptr(obj));
        o->reference_object_id = native ? native->instance_id : 0;
    }
}

RADICAL_ICALL("UnityEngine.Playables.PlayableOutputHandle::SetUserData_Injected(UnityEngine.Playables.PlayableOutputHandle&,UnityEngine.Object)",
              void, playable_output_set_user_data, (ManagedHandle* self, Il2CppObject* obj)) {
    if (PlayableOutput* o = output_of(self)) {
        Object* native = object_from_ptr(managed::cached_ptr(obj));
        o->user_data_id = native ? native->instance_id : 0;
    }
}

RADICAL_ICALL("UnityEngine.Playables.PlayableOutputHandle::AddNotificationReceiver_Injected(UnityEngine.Playables.PlayableOutputHandle&,UnityEngine.Playables.INotificationReceiver)",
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

// --- UnityEngine.Animations.*Playable* & AudioPlayableOutput --------------------------------

RADICAL_ICALL("UnityEngine.Animations.AnimationClipPlayable::CreateHandleInternal_Injected(UnityEngine.Playables.PlayableGraph&,UnityEngine.AnimationClip,UnityEngine.Playables.PlayableHandle&)",
              bool, anim_clip_playable_create,
              (ManagedHandle* graph, Il2CppObject* clip_obj, ManagedHandle* handle)) {
    PlayableNode* n = nullptr;
    if (!create_node(graph, NodeKind::AnimationClip, handle, &n)) return false;
    if (auto* c = object_cast<AnimationClip>(managed::cached_ptr(clip_obj))) {
        n->clip_id = c->instance_id;
        n->duration = double(c->length);
        n->loop_time = c->loop_time;
    } else {
        n->duration = 0.0;
    }
    return true;
}

RADICAL_ICALL("UnityEngine.Animations.AnimationClipPlayable::SetApplyFootIKInternal(UnityEngine.Playables.PlayableHandle&,System.Boolean)",
              void, anim_clip_playable_set_foot_ik, (ManagedHandle* handle, bool value)) {
    if (PlayableNode* n = node_of(handle)) n->apply_foot_ik = value;
}

RADICAL_ICALL("UnityEngine.Animations.AnimationClipPlayable::SetLoopTimeInternal(UnityEngine.Playables.PlayableHandle&,System.Boolean)",
              void, anim_clip_playable_set_loop_time, (ManagedHandle* handle, bool value)) {
    if (PlayableNode* n = node_of(handle)) n->loop_time = value;
}

RADICAL_ICALL("UnityEngine.Animations.AnimationClipPlayable::SetOverrideLoopTimeInternal(UnityEngine.Playables.PlayableHandle&,System.Boolean)",
              void, anim_clip_playable_set_override_loop_time, (ManagedHandle* handle, bool value)) {
    if (PlayableNode* n = node_of(handle)) n->override_loop_time = value;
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

RADICAL_ICALL("UnityEngine.Animations.AnimationLayerMixerPlayable::SetLayerMaskFromAvatarMaskInternal(UnityEngine.Playables.PlayableHandle&,System.UInt32,UnityEngine.AvatarMask)",
              void, anim_layer_mixer_set_mask, (ManagedHandle* handle, uint32_t layer_index, Il2CppObject* mask)) {
    PlayableNode* n = node_of(handle);
    if (!n || layer_index > 1024u) return;
    if (n->layer_masks.size() <= layer_index) n->layer_masks.resize(size_t(layer_index) + 1, 0);
    Object* native = object_from_ptr(managed::cached_ptr(mask));
    n->layer_masks[layer_index] = native ? native->instance_id : 0;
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

RADICAL_ICALL("UnityEngine.Animations.AnimationPlayableGraphExtensions::InternalCreateAnimationOutput(UnityEngine.Playables.PlayableGraph&,System.String,UnityEngine.Playables.PlayableOutputHandle&)",
              bool, anim_playable_graph_create_output,
              (ManagedHandle* graph, Il2CppString* name, ManagedHandle* handle)) {
    return create_output(graph, OutputKind::Animation, name, handle);
}

RADICAL_ICALL("UnityEngine.Animations.AnimationPlayableOutput::InternalSetTarget(UnityEngine.Playables.PlayableOutputHandle&,UnityEngine.Animator)",
              void, anim_playable_output_set_target, (ManagedHandle* handle, Il2CppObject* target)) {
    if (PlayableOutput* o = output_of(handle)) {
        auto* a = object_cast<Animator>(managed::cached_ptr(target));
        o->target_animator_id = a ? a->instance_id : 0;
    }
}

RADICAL_ICALL("UnityEngine.Audio.AudioPlayableOutput::InternalSetEvaluateOnSeek(UnityEngine.Playables.PlayableOutputHandle&,System.Boolean)",
              void, audio_playable_output_set_eval_on_seek, (ManagedHandle* handle, bool value)) {
    if (PlayableOutput* o = output_of(handle)) o->evaluate_on_seek = value;
}

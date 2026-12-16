#include "player/player_loop.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "core/log.h"
#include "core/profile.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"

namespace radical::player_loop {

namespace {

// Unity 6's default player loop for a standalone player: the top-level systems in order, each with its native
// systems in order. A system whose type this version's UnityEngine.CoreModule lacks is still listed (with a null
// type) so the tree keeps its shape in a stripped build, unless it is marked '?': those are newer than 6000.0
// (InsightsUpdate, TilemapRendererEarlyUpdate, AccessibilityLateUpdate, RenderAs2DUpdate) and are listed only when
// the type exists. Obsolete types (TimeUpdate.ProfilerStartFrame, Initialization.PlayerUpdateTime,
// EarlyUpdate.ProfilerStartFrame, EarlyUpdate.TangoUpdate) are not in the default loop.
constexpr const char* kTimeUpdate[] = {"WaitForLastPresentationAndUpdateTime"};
constexpr const char* kInitialization[] = {"ProfilerStartFrame",  "UpdateCameraMotionVectors", "DirectorSampleTime",
                                       "AsyncUploadTimeSlicedUpdate", "SynchronizeInputs", "SynchronizeState",
                                       "XREarlyUpdate"};
constexpr const char* kEarlyUpdate[] = {
    "PollPlayerConnection",        "PollHtcsPlayerConnection",
    "GpuTimestamp",                "AnalyticsCoreStatsUpdate",
    "?InsightsUpdate",             "UnityWebRequestUpdate",
    "ExecuteMainThreadJobs",       "ProcessMouseInWindow",
    "ClearIntermediateRenderers",  "ClearLines",
    "PresentBeforeUpdate",         "ResetFrameStatsAfterPresent",
    "UpdateAsyncInstantiate",      "UpdateAsyncReadbackManager",
    "UpdateStreamingManager",      "UpdateTextureStreamingManager",
    "UpdatePreloading",            "UpdateContentLoading",
    "RendererNotifyInvisible",     "PlayerCleanupCachedData",
    "UpdateMainGameViewRect",      "UpdateCanvasRectTransform",
    "XRUpdate",                    "UpdateInputManager",
    "ProcessRemoteInput",          "ScriptRunDelayedStartupFrame",
    "UpdateKinect",                "DeliverIosPlatformEvents",
    "ARCoreUpdate",                "DispatchEventQueueEvents",
    "Physics2DEarlyUpdate",        "PhysicsResetInterpolatedTransformPosition",
    "SpriteAtlasManagerUpdate",    "?TilemapRendererEarlyUpdate",
    "PerformanceAnalyticsUpdate",
};
constexpr const char* kFixedUpdate[] = {
    "ClearLines",          "NewInputFixedUpdate",          "DirectorFixedSampleTime",
    "AudioFixedUpdate",    "ScriptRunBehaviourFixedUpdate", "DirectorFixedUpdate",
    "LegacyFixedAnimationUpdate", "XRFixedUpdate",          "PhysicsFixedUpdate",
    "Physics2DFixedUpdate", "PhysicsClothFixedUpdate",      "DirectorFixedUpdatePostPhysics",
    "ScriptRunDelayedFixedFrameRate",
};
constexpr const char* kPreUpdate[] = {
    "PhysicsUpdate", "Physics2DUpdate", "PhysicsClothUpdate", "CheckTexFieldInput", "IMGUISendQueuedEvents",
    "NewInputUpdate", "InputForUIUpdate", "SendMouseEvents", "AIUpdate", "WindUpdate", "UpdateVideo",
};
constexpr const char* kUpdate[] = {"ScriptRunBehaviourUpdate", "ScriptRunDelayedDynamicFrameRate", "ScriptRunDelayedTasks",
                               "DirectorUpdate"};
constexpr const char* kPreLateUpdate[] = {
    "AIUpdatePostScript",       "DirectorUpdateAnimationBegin",  "LegacyAnimationUpdate",
    "DirectorUpdateAnimationEnd", "DirectorDeferredEvaluate",    "AccessibilityUpdate",
    "UIElementsUpdatePanels",   "EndGraphicsJobsAfterScriptUpdate", "ConstraintManagerUpdate",
    "ParticleSystemBeginUpdateAll", "Physics2DLateUpdate",       "PhysicsLateUpdate",
    "ScriptRunBehaviourLateUpdate",
};
constexpr const char* kPostLateUpdate[] = {
    "PlayerSendFrameStarted",     "DirectorLateUpdate",        "ScriptRunDelayedDynamicFrameRate",
    "PhysicsSkinnedClothBeginUpdate", "UpdateRectTransform",   "UpdateCanvasRectTransform",
    "PlayerUpdateCanvases",       "?AccessibilityLateUpdate",  "UpdateAudio",
    "VFXUpdate",                  "ParticleSystemEndUpdateAll", "EndGraphicsJobsAfterScriptLateUpdate",
    "UpdateCustomRenderTextures", "XRPostLateUpdate",          "UpdateAllRenderers",
    "UpdateLightProbeProxyVolumes", "EnlightenRuntimeUpdate",  "UpdateAllSkinnedMeshes",
    "ProcessWebSendMessages",     "?RenderAs2DUpdate",         "SortingGroupsUpdate",
    "UpdateVideoTextures",        "UpdateVideo",               "DirectorRenderImage",
    "PlayerEmitCanvasGeometry",   "UIElementsRepaintPanels",   "PhysicsSkinnedClothFinishUpdate",
    "FinishFrameRendering",       "BatchModeUpdate",           "UIElementsRenderBatchModeOffscreen",
    "PlayerSendFrameComplete",    "UpdateCaptureScreenshot",   "PresentAfterDraw",
    "ClearImmediateRenderers",    "PlayerSendFramePostPresent", "UpdateResolution",
    "InputEndFrame",              "TriggerEndOfFrameCallbacks", "GUIClearEvents",
    "ShaderHandleErrors",         "ResetInputAxis",            "ThreadedLoadingDebug",
    "ProfilerSynchronizeStats",   "MemoryFrameMaintenance",    "ExecuteGameCenterCallbacks",
    "XRPreEndFrame",              "ProfilerEndFrame",          "GraphicsWarmupPreloadedShaders",
    "ObjectDispatcherPostLateUpdate",
};

struct Group {
    const char* name;
    const char* const* systems;
    size_t count;
};
#define RADICAL_GROUP(n, a) {n, a, sizeof(a) / sizeof(a[0])}
constexpr Group kGroups[] = {
    RADICAL_GROUP("TimeUpdate", kTimeUpdate),       RADICAL_GROUP("Initialization", kInitialization),
    RADICAL_GROUP("EarlyUpdate", kEarlyUpdate),     RADICAL_GROUP("FixedUpdate", kFixedUpdate),
    RADICAL_GROUP("PreUpdate", kPreUpdate),         RADICAL_GROUP("Update", kUpdate),
    RADICAL_GROUP("PreLateUpdate", kPreLateUpdate), RADICAL_GROUP("PostLateUpdate", kPostLateUpdate),
};
#undef RADICAL_GROUP

// Every native system of the table gets a row; its updateFunction is the address of its slot here, an opaque native
// pointer that tells Radical's systems apart from the game's once SetPlayerLoop hands the tree back.
constexpr size_t kMaxRows = 256;
constexpr size_t row_count() {
    size_t n = 0;
    for (const Group& g : kGroups) n += g.count;
    return n;
}
static_assert(row_count() <= kMaxRows, "a slot per native system");
uintptr_t g_native_slots[kMaxRows];
uintptr_t g_fixed_loop_condition;  // FixedUpdate's loopConditionFunction (the per-step loop)

const char* system_name(const char* s) { return *s == '?' ? s + 1 : s; }

// Row of (group, system), -1 if not in the table.
int row_of(const char* group, const char* system) {
    int row = 0;
    for (const Group& g : kGroups) {
        for (size_t i = 0; i < g.count; i++, row++)
            if (std::strcmp(g.name, group) == 0 && std::strcmp(system_name(g.systems[i]), system) == 0) return row;
    }
    return -1;
}

int row_of_slot(intptr_t fn) {
    auto p = static_cast<uintptr_t>(fn);
    auto base = reinterpret_cast<uintptr_t>(&g_native_slots[0]);
    if (p < base || p >= base + sizeof(g_native_slots)) return -1;
    return int((p - base) / sizeof(uintptr_t));
}

struct AnchorName {
    const char* group;
    const char* system;
};
const AnchorName kAnchors[] = {
    {"TimeUpdate", "WaitForLastPresentationAndUpdateTime"},
    {"EarlyUpdate", "UpdateInputManager"},
    {"EarlyUpdate", "ScriptRunDelayedStartupFrame"},
    {"EarlyUpdate", "PhysicsResetInterpolatedTransformPosition"},
    {"FixedUpdate", nullptr},
    {"FixedUpdate", "ScriptRunBehaviourFixedUpdate"},
    {"FixedUpdate", "PhysicsFixedUpdate"},
    {"FixedUpdate", "Physics2DFixedUpdate"},
    {"FixedUpdate", "ScriptRunDelayedFixedFrameRate"},
    {"PreUpdate", "PhysicsUpdate"},
    {"PreUpdate", "Physics2DUpdate"},
    {"PreUpdate", "AIUpdate"},
    {"Update", "ScriptRunBehaviourUpdate"},
    {"Update", "ScriptRunDelayedDynamicFrameRate"},
    {"Update", "ScriptRunDelayedTasks"},
    {"Update", "DirectorUpdate"},
    {"PreLateUpdate", "AIUpdatePostScript"},
    {"PreLateUpdate", "DirectorUpdateAnimationBegin"},
    {"PreLateUpdate", "LegacyAnimationUpdate"},
    {"PreLateUpdate", "ParticleSystemBeginUpdateAll"},
    {"PreLateUpdate", "ScriptRunBehaviourLateUpdate"},
    {"PostLateUpdate", "ScriptRunDelayedDynamicFrameRate"},
    {"PostLateUpdate", "FinishFrameRendering"},
    {"PostLateUpdate", "TriggerEndOfFrameCallbacks"},
};
static_assert(sizeof(kAnchors) / sizeof(kAnchors[0]) == size_t(Native::Count), "an anchor per Native");

// --- The PlayerLoop types of UnityEngine.CoreModule ------------------------------------------------------------

bool is_dn2cpp() { return il2cpp::il2cpp_array_data_ptr != nullptr; }

Il2CppObject* type_object(Il2CppClass* k) {
    return k ? il2cpp::il2cpp_type_get_object(il2cpp::il2cpp_class_get_type(k)) : nullptr;
}

// --- Trees -----------------------------------------------------------------------------------------------------

// One system of a tree, in depth-first order (PlayerLoopSystemInternal).
struct Node {
    Il2CppGCHandle type = nullptr;      // strong handle of its System.Type, or null
    Il2CppGCHandle delegate = nullptr;  // strong handle of its updateDelegate, or null
    intptr_t update_function = 0;
    intptr_t loop_condition = 0;
    int32_t descendants = 0;  // numSubSystems: every system below it, not just its children
    int row = -1;             // Radical's native system, or -1
    std::string label;
    // Set once with the tree, so a frame's calls neither allocate nor look anything up:
    std::string what;                    // "PlayerLoop <label>": names the system in phases and exception records
    const MethodInfo* invoke = nullptr;  // IL2CPP: its delegate's Invoke
    uint64_t calls = 0;
};

// A system of the default tree, before it becomes a managed array.
struct DefaultNode {
    Il2CppClass* klass;
    intptr_t update_function;
    intptr_t loop_condition;
    int32_t descendants;
};

constexpr size_t kGroupCount = sizeof(kGroups) / sizeof(kGroups[0]);
std::vector<DefaultNode> g_default_tree;
Il2CppClass* g_fixed_group_class = nullptr;
bool g_default_built = false;

int group_index_of(const char* name) {
    if (!name) return -1;
    for (size_t g = 0; g < kGroupCount; g++)
        if (kGroups[g].name[0] == name[0] && std::strcmp(kGroups[g].name, name) == 0) return int(g);
    return -1;
}

// Scans UnityEngine.CoreModule once to match the group types (UnityEngine.PlayerLoop.Update) and their nested
// system types directly into the static kGroups table, then caches the default tree. (dn2cpp builds record
// declaring types since RadicalBackend reads them from metadata; older builds need a rebuild.)
const std::vector<DefaultNode>& cached_default_tree() {
    if (g_default_built) return g_default_tree;
    g_default_built = true;

    Il2CppClass* group_classes[kGroupCount] = {};
    Il2CppClass* row_classes[row_count()] = {};
    size_t group_row_base[kGroupCount] = {};
    size_t base = 0;
    for (size_t g = 0; g < kGroupCount; g++) {
        group_row_base[g] = base;
        base += kGroups[g].count;
    }

    size_t found_types = 0;
    if (const Il2CppImage* image = managed::find_image("UnityEngine.CoreModule.dll")) {
        const size_t n = il2cpp::il2cpp_image_get_class_count(image);
        for (size_t i = 0; i < n; i++) {
            auto* k = const_cast<Il2CppClass*>(il2cpp::il2cpp_image_get_class(image, i));
            if (!k) continue;
            if (Il2CppClass* decl = il2cpp::il2cpp_class_get_declaring_type(k)) {
                const char* dns = il2cpp::il2cpp_class_get_namespace(decl);
                if (!dns || dns[0] != 'U' || std::strcmp(dns, "UnityEngine.PlayerLoop") != 0 ||
                    il2cpp::il2cpp_class_get_declaring_type(decl))
                    continue;
                found_types++;
                const int gi = group_index_of(il2cpp::il2cpp_class_get_name(decl));
                if (gi < 0) continue;
                const char* name = il2cpp::il2cpp_class_get_name(k);
                if (!name) continue;
                const Group& grp = kGroups[size_t(gi)];
                const size_t rb = group_row_base[size_t(gi)];
                for (size_t j = 0; j < grp.count; j++) {
                    const char* sname = system_name(grp.systems[j]);
                    if (sname[0] == name[0] && std::strcmp(sname, name) == 0) {
                        row_classes[rb + j] = k;
                        break;
                    }
                }
                continue;
            }
            const char* ns = il2cpp::il2cpp_class_get_namespace(k);
            if (!ns || ns[0] != 'U' || std::strcmp(ns, "UnityEngine.PlayerLoop") != 0) continue;
            found_types++;
            const int gi = group_index_of(il2cpp::il2cpp_class_get_name(k));
            if (gi >= 0) group_classes[size_t(gi)] = k;
        }
        RLOG("playerloop", "UnityEngine.PlayerLoop: %zu types in UnityEngine.CoreModule", found_types);
    }

    g_default_tree.reserve(1 + kGroupCount + row_count());
    g_default_tree.push_back({nullptr, 0, 0, 0});  // the root
    int row = 0;
    for (size_t gi = 0; gi < kGroupCount; gi++) {
        const Group& g = kGroups[gi];
        const bool is_fixed = std::strcmp(g.name, "FixedUpdate") == 0;
        if (is_fixed) g_fixed_group_class = group_classes[gi];
        const size_t at = g_default_tree.size();
        g_default_tree.push_back({group_classes[gi], 0, is_fixed ? intptr_t(&g_fixed_loop_condition) : 0, 0});
        for (size_t i = 0; i < g.count; i++, row++) {
            Il2CppClass* k = row_classes[size_t(row)];
            if (!k && g.systems[i][0] == '?') continue;
            g_default_tree.push_back({k, intptr_t(&g_native_slots[row]), 0, 0});
        }
        g_default_tree[at].descendants = int32_t(g_default_tree.size() - at - 1);
    }
    g_default_tree[0].descendants = int32_t(g_default_tree.size() - 1);
    return g_default_tree;
}

// TEST-ONLY (set_tree_for_test): called instead of a managed system's delegate, which is then not a GC handle.
void (*g_test_run)(size_t index) = nullptr;

void free_tree(std::vector<Node>& tree) {
    for (Node& n : tree) {
        if (g_test_run) continue;
        if (n.type) il2cpp::il2cpp_gchandle_free(n.type);
        if (n.delegate) il2cpp::il2cpp_gchandle_free(n.delegate);
    }
    tree.clear();
}

// The tree the frame runs, and the one SetPlayerLoop set since (applied at the next frame's start).
std::vector<Node> g_active;
std::vector<Node> g_pending;
bool g_has_pending = false;
bool g_set = false;  // SetPlayerLoop has been called: g_active/g_pending, not the default, is current

// The frame's walk over g_active.
bool g_has_delegates = false;
std::vector<size_t> g_delegate_indices;  // sorted indices in g_active with non-null delegate
int g_anchor_pos[size_t(Native::Count)];
size_t g_cursor = 0;
std::string g_where;

// UnityEngine.LowLevel.PlayerLoopSystemInternal's layout.
struct Layout {
    Il2CppClass* klass = nullptr;
    size_t type = 0, delegate = 0, update_function = 0, loop_condition = 0, num_sub_systems = 0;
    size_t stride = 0;
    bool ok = false;
};

const Layout& layout() {
    static Layout l;
    static bool done = false;
    if (done) return l;
    done = true;
    l.klass = managed::find_class("UnityEngine.CoreModule.dll", "UnityEngine.LowLevel", "PlayerLoopSystemInternal");
    if (!l.klass) {
        RWARN("playerloop", "UnityEngine.LowLevel.PlayerLoopSystemInternal not found");
        return l;
    }
    const size_t header = managed::object_header_size();
    auto off = [&](const char* name, size_t* out) {
        FieldInfo* f = il2cpp::il2cpp_class_get_field_from_name(l.klass, name);
        if (!f) return false;
        *out = il2cpp::il2cpp_field_get_offset(f) - header;
        return true;
    };
    l.ok = off("type", &l.type) && off("updateDelegate", &l.delegate) && off("updateFunction", &l.update_function) &&
           off("loopConditionFunction", &l.loop_condition) && off("numSubSystems", &l.num_sub_systems);
    l.stride = size_t(il2cpp::il2cpp_class_array_element_size(l.klass));
    if (!l.ok || !l.stride) {
        RWARN("playerloop", "PlayerLoopSystemInternal: unexpected layout");
        l.ok = false;
    }
    return l;
}

std::string type_label(Il2CppObject* type) {
    if (!type) return std::string();
    Il2CppClass* k = il2cpp::il2cpp_class_from_system_type(reinterpret_cast<Il2CppReflectionType*>(type));
    return k ? managed::class_full_name(k) : std::string("?");
}

template <class FillFn>
Il2CppArray* build_array(size_t count, FillFn&& fill) {
    const Layout& l = layout();
    if (!l.ok) return nullptr;
    Il2CppArray* arr = il2cpp::il2cpp_array_new(l.klass, count);
    if (!arr) return nullptr;
    auto* data = static_cast<uint8_t*>(managed::array_data(arr));
    auto* holder = reinterpret_cast<Il2CppObject*>(arr);
    for (size_t i = 0; i < count; i++) {
        uint8_t* e = data + i * l.stride;
        Il2CppObject* type = nullptr;
        Il2CppObject* del = nullptr;
        intptr_t update_function = 0;
        intptr_t loop_condition = 0;
        int32_t descendants = 0;
        fill(i, type, del, update_function, loop_condition, descendants);
        managed::store_ref(holder, e + l.type, type);
        managed::store_ref(holder, e + l.delegate, del);
        std::memcpy(e + l.update_function, &update_function, sizeof(intptr_t));
        std::memcpy(e + l.loop_condition, &loop_condition, sizeof(intptr_t));
        std::memcpy(e + l.num_sub_systems, &descendants, sizeof(int32_t));
    }
    return arr;
}

Il2CppArray* default_array() {
    const std::vector<DefaultNode>& tree = cached_default_tree();
    return build_array(tree.size(), [&](size_t i, Il2CppObject*& type, Il2CppObject*& del, intptr_t& update_function,
                                        intptr_t& loop_condition, int32_t& descendants) {
        const DefaultNode& n = tree[i];
        type = type_object(n.klass);
        del = nullptr;
        update_function = n.update_function;
        loop_condition = n.loop_condition;
        descendants = n.descendants;
    });
}

Il2CppArray* tree_array(const std::vector<Node>& tree) {
    return build_array(tree.size(), [&](size_t i, Il2CppObject*& type, Il2CppObject*& del, intptr_t& update_function,
                                        intptr_t& loop_condition, int32_t& descendants) {
        const Node& n = tree[i];
        type = n.type ? il2cpp::il2cpp_gchandle_get_target(n.type) : nullptr;
        del = n.delegate ? il2cpp::il2cpp_gchandle_get_target(n.delegate) : nullptr;
        update_function = n.update_function;
        loop_condition = n.loop_condition;
        descendants = n.descendants;
    });
}

void log_tree_change(const std::vector<Node>& tree) {
    size_t managed_systems = 0;
    for (const Node& n : tree)
        if (n.delegate) managed_systems++;
    RLOG("playerloop", "SetPlayerLoop: %zu systems, %zu with an update delegate", tree.size(), managed_systems);
    for (size_t i = 0; i < tree.size(); i++)
        if (tree[i].delegate) RLOG("playerloop", "  [%zu] %s", i, tree[i].label.c_str());
}

void set_tree(Il2CppArray* arr) {
    const Layout& l = layout();
    if (!l.ok) return;
    std::vector<Node> tree;
    const uint32_t n = arr ? il2cpp::il2cpp_array_length(arr) : 0;
    auto* data = static_cast<uint8_t*>(managed::array_data(arr));
    tree.resize(n);
    std::vector<size_t> parents;  // ancestors still open at i
    parents.reserve(8);
    for (uint32_t i = 0; i < n; i++) {
        while (!parents.empty() && size_t(i) > parents.back() + size_t(tree[parents.back()].descendants))
            parents.pop_back();
        const uint8_t* e = data + size_t(i) * l.stride;
        Node& node = tree[i];
        Il2CppObject* type = *reinterpret_cast<Il2CppObject* const*>(e + l.type);
        Il2CppObject* del = *reinterpret_cast<Il2CppObject* const*>(e + l.delegate);
        std::memcpy(&node.update_function, e + l.update_function, sizeof(intptr_t));
        std::memcpy(&node.loop_condition, e + l.loop_condition, sizeof(intptr_t));
        std::memcpy(&node.descendants, e + l.num_sub_systems, sizeof(int32_t));
        // A malformed count would make the walk leave the array: keep every subtree inside it.
        node.descendants = std::max<int32_t>(0, std::min<int32_t>(node.descendants, int32_t(n - i - 1)));
        // Only top-level groups (parents.size() == 1, used as group prefixes) and systems with an update delegate
        // ever display or record their label/what; skip type reflection and string allocations for the ~140
        // native non-delegate leaves.
        if (del || parents.size() == 1) {
            node.label = type_label(type);
            if (node.label.empty()) node.label = "(no type)";
            if (parents.size() >= 2) node.label = tree[parents[1]].label + "/" + node.label;
            if (del) node.what = "PlayerLoop " + node.label;
        }
        if (type) node.type = il2cpp::il2cpp_gchandle_new(type, false);
        if (del) node.delegate = il2cpp::il2cpp_gchandle_new(del, false);
        if (del && !is_dn2cpp())
            node.invoke = il2cpp::il2cpp_class_get_method_from_name(il2cpp::il2cpp_object_get_class(del), "Invoke", 0);
        node.row = row_of_slot(node.update_function);
        parents.push_back(i);
    }
    log_tree_change(tree);
    free_tree(g_pending);
    g_pending = std::move(tree);
    g_has_pending = true;
    g_set = true;
}

// Where Radical's anchors are in g_active (-1: removed).
void locate_anchors() {
    static int anchor_rows[size_t(Native::Count)];
    static bool anchor_rows_init = false;
    if (!anchor_rows_init) {
        anchor_rows_init = true;
        for (size_t a = 0; a < size_t(Native::Count); a++)
            anchor_rows[a] = kAnchors[a].system ? row_of(kAnchors[a].group, kAnchors[a].system) : -1;
    }
    for (int& p : g_anchor_pos) p = -1;
    (void)cached_default_tree();
    Il2CppObject* fixed_type_obj = nullptr;
    bool resolved_fixed_type = false;
    for (size_t i = 0; i < g_active.size(); i++) {
        const Node& n = g_active[i];
        if (n.row >= 0) {
            for (size_t a = 0; a < size_t(Native::Count); a++) {
                if (g_anchor_pos[a] < 0 && anchor_rows[a] == n.row) g_anchor_pos[a] = int(i);
            }
        }
        const size_t fixed = size_t(Native::FixedUpdateGroup);
        if (g_anchor_pos[fixed] < 0) {
            bool is_fixed = n.loop_condition == intptr_t(&g_fixed_loop_condition);
            if (!is_fixed && g_fixed_group_class && n.type) {
                if (!resolved_fixed_type) {
                    resolved_fixed_type = true;
                    fixed_type_obj = type_object(g_fixed_group_class);
                }
                Il2CppObject* t = il2cpp::il2cpp_gchandle_get_target(n.type);
                is_fixed = t && t == fixed_type_obj;
            }
            if (is_fixed) g_anchor_pos[fixed] = int(i);
        }
    }
}

// --- Running the game's systems --------------------------------------------------------------------------------

// dn2cpp: calls a delegate's invocation list the way dn2cpp's generated invokers do (prev first, then
// method(target)). No catch here: as in .NET, an exception out of one handler skips the rest of the list.
void call_dn2cpp_delegate(Il2CppObject* del, size_t header) {
    auto* base = reinterpret_cast<uint8_t*>(del);
    void* target = *reinterpret_cast<void**>(base + header);
    void* method = *reinterpret_cast<void**>(base + header + sizeof(void*));
    auto* prev = *reinterpret_cast<Il2CppObject**>(base + header + 2 * sizeof(void*));
    if (prev) call_dn2cpp_delegate(prev, header);
    if (method) reinterpret_cast<void (*)(void*)>(method)(target);
}

// The whole invocation list; false if an exception left it.
bool call_dn2cpp_update_function(Il2CppObject* del, size_t header) {
    try {
        call_dn2cpp_delegate(del, header);
        return true;
    } catch (...) {
        return false;
    }
}

// Calls a system's UpdateFunction (a void() delegate). IL2CPP: its Invoke, exceptions caught and counted by
// managed::invoke. dn2cpp: through its method pointers, an exception counted here.
void invoke_update_function(const Node& n, Il2CppObject* del) {
    if (!is_dn2cpp()) {
        if (n.invoke) managed::invoke(n.invoke, del, nullptr, n.what.c_str());
        return;
    }
    managed::DispatchScope dispatch;
    if (!call_dn2cpp_update_function(del, managed::object_header_size()))
        managed::record_exception(n.what.c_str(), "managed exception out of a PlayerLoop system (dn2cpp; no details)");
}

// Sets the phase "<where> <what>" without allocating.
void set_system_phase(const std::string& what) {
    char buf[256];
    size_t len = std::min(g_where.size(), sizeof buf - 1);
    std::memcpy(buf, g_where.data(), len);
    if (len < sizeof buf - 1) buf[len++] = ' ';
    const size_t w = std::min(what.size(), sizeof buf - 1 - len);
    std::memcpy(buf + len, what.data(), w);
    icalls::set_phase(buf, len + w);
}

void run_range(size_t from, size_t to) {
    to = std::min(to, g_active.size());
    if (from >= to || g_delegate_indices.empty()) return;
    // Fast skip: most ranges between native anchors contain no managed delegates.
    size_t di = 0;
    const size_t dn = g_delegate_indices.size();
    while (di < dn && g_delegate_indices[di] < from) di++;
    if (di >= dn || g_delegate_indices[di] >= to) return;
    static profile::Counter* const counter = profile::counter("player: PlayerLoop systems");
    profile::Scope timed(counter);
    char saved[256];
    bool phase_set = false;
    for (; di < dn; di++) {
        const size_t i = g_delegate_indices[di];
        if (i >= to) break;
        Node& n = g_active[i];
        if (g_test_run) {
            n.calls++;
            g_test_run(i);
            continue;
        }
        Il2CppObject* del = il2cpp::il2cpp_gchandle_get_target(n.delegate);
        if (!del) continue;
        if (!phase_set) {
            icalls::current_phase_copy(saved, sizeof saved);
            phase_set = true;
        }
        n.calls++;
        set_system_phase(n.what);
        invoke_update_function(n, del);
    }
    if (phase_set) icalls::set_phase(saved, std::strlen(saved));
}

size_t subtree_end(size_t i) { return i + 1 + size_t(g_active[i].descendants); }

}  // namespace

void begin_frame(const std::string& where) {
    if (g_has_pending) {
        free_tree(g_active);
        g_active = std::move(g_pending);
        g_pending.clear();
        g_has_pending = false;
        g_delegate_indices.clear();
        for (size_t i = 0; i < g_active.size(); i++)
            if (g_active[i].delegate) g_delegate_indices.push_back(i);
        g_has_delegates = !g_delegate_indices.empty();
        locate_anchors();
    }
    g_cursor = 1;  // past the root
    if (g_has_delegates) g_where = where;
}

void run_to(Native n) {
    if (!g_has_delegates) return;
    const int p = g_anchor_pos[size_t(n)];
    if (p < 0 || size_t(p) < g_cursor) return;
    run_range(g_cursor, size_t(p));
    g_cursor = size_t(p) + 1;
}

void enter_fixed_update() {
    if (!g_has_delegates) return;
    const int g = g_anchor_pos[size_t(Native::FixedUpdateGroup)];
    if (g < 0 || g_cursor > size_t(g)) return;
    run_range(g_cursor, size_t(g));
    g_cursor = size_t(g);
}

void begin_fixed_step() {
    if (!g_has_delegates) return;
    const int g = g_anchor_pos[size_t(Native::FixedUpdateGroup)];
    if (g < 0) return;
    if (g_cursor <= size_t(g)) run_range(g_cursor, size_t(g));
    run_range(size_t(g), size_t(g) + 1);  // the group's own delegate, if it has one
    g_cursor = size_t(g) + 1;
}

void end_fixed_step() {
    if (!g_has_delegates) return;
    const int g = g_anchor_pos[size_t(Native::FixedUpdateGroup)];
    if (g < 0) return;
    const size_t end = subtree_end(size_t(g));
    if (g_cursor < end) run_range(g_cursor, end);
    g_cursor = std::max(g_cursor, end);
}

void end_fixed_steps() {
    if (!g_has_delegates) return;
    const int g = g_anchor_pos[size_t(Native::FixedUpdateGroup)];
    if (g < 0) return;
    if (g_cursor <= size_t(g)) run_range(g_cursor, size_t(g));  // no step this frame: what comes before it only
    g_cursor = std::max(g_cursor, subtree_end(size_t(g)));
}

void end_frame() {
    if (!g_has_delegates) return;
    run_range(g_cursor, g_active.size());
    g_cursor = g_active.size();
}

void log_summary() {
    if (!g_set) return;
    size_t managed_systems = 0;
    for (const Node& n : g_active)
        if (n.delegate) managed_systems++;
    RLOG("playerloop", "player loop at the end: %zu systems, %zu with an update delegate%s", g_active.size(),
         managed_systems, g_has_pending ? " (a newer SetPlayerLoop not yet applied)" : "");
    for (const Node& n : g_active)
        if (n.delegate)
            RLOG("playerloop", "  %s: ran %llu times", n.label.c_str(), static_cast<unsigned long long>(n.calls));
}

void execute_synchronization_context_tasks() {
    static const MethodInfo* method = nullptr;
    static bool looked = false;
    if (!looked) {
        looked = true;
        if (Il2CppClass* k = managed::find_class("UnityEngine.CoreModule.dll", "UnityEngine", "UnitySynchronizationContext"))
            method = il2cpp::il2cpp_class_get_method_from_name(k, "ExecuteTasks", 0);
        if (!method) RLOG("playerloop", "UnitySynchronizationContext.ExecuteTasks not found: posted tasks won't run");
    }
    if (method) managed::invoke(method, nullptr, nullptr, "UnitySynchronizationContext.ExecuteTasks");
}

bool call_dn2cpp_delegate_for_test(void* del, size_t header) {
    return call_dn2cpp_update_function(static_cast<Il2CppObject*>(del), header);
}

void set_tree_for_test(const std::vector<TestSystem>& tree, void (*on_run)(size_t index)) {
    g_test_run = on_run;
    std::vector<Node> nodes(tree.size());
    for (size_t i = 0; i < tree.size(); i++) {
        const TestSystem& t = tree[i];
        Node& n = nodes[i];
        n.descendants = t.descendants;
        if (t.managed) n.delegate = reinterpret_cast<Il2CppGCHandle>(uintptr_t(1));
        if (t.group && t.system) {
            n.row = row_of(t.group, t.system);
            if (n.row >= 0) n.update_function = intptr_t(&g_native_slots[n.row]);
        }
        if (t.fixed_group) n.loop_condition = intptr_t(&g_fixed_loop_condition);
        n.label = t.system ? t.system : (t.group ? t.group : "test");
        n.what = "PlayerLoop " + n.label;
    }
    free_tree(g_pending);
    g_pending = std::move(nodes);
    g_has_pending = true;
    g_set = true;
}

}  // namespace radical::player_loop

using namespace radical;

// PlayerLoop.GetDefaultPlayerLoop: Unity's default tree for this version, with Radical's native systems.
RADICAL_ICALL("UnityEngine.LowLevel.PlayerLoop::GetDefaultPlayerLoopInternal()", Il2CppArray*,
              player_loop_get_default, ()) {
    return player_loop::default_array();
}

// PlayerLoop.GetCurrentPlayerLoop: the last tree SetPlayerLoop set (even if it takes effect next frame), else the
// default.
RADICAL_ICALL("UnityEngine.LowLevel.PlayerLoop::GetCurrentPlayerLoopInternal()", Il2CppArray*,
              player_loop_get_current, ()) {
    using namespace player_loop;
    if (!g_set) return default_array();
    return tree_array(g_has_pending ? g_pending : g_active);
}

RADICAL_ICALL("UnityEngine.LowLevel.PlayerLoop::SetPlayerLoopInternal(UnityEngine.LowLevel.PlayerLoopSystemInternal[])",
              void, player_loop_set, (Il2CppArray * loop)) {
    player_loop::set_tree(loop);
}

// Headless tests of the active-started tick dispatch lists (FixedUpdate, Update, LateUpdate) in player.cpp:
// 1. Disable -> compact out -> re-enable moves the script to the end, as Unity's lists keep the order scripts were
//    enabled in (tests/conformance start-order-reenable), for both OnEnable and no-OnEnable (fast-path) scripts;
// 2. A script made earlier but enabled later runs after the ones enabled before it (enable order, not creation);
// 3. Deferred Destroy + DestroyImmediate followed by end-of-frame flush prunes dead entries with no dangling pointers;
// 4. Mutating the tick list during a running Update dispatch (disable, destroy_immediate, out-of-order re-enable,
//    and new script activation) stays safe and converges to enable order on the next frame.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

#include "assets/assets.h"
#include "core/object.h"
#include "core/profile.h"
#include "test_env.h"
#include "player/player.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"
#include "test_assert.h"
#include "test_runner.h"

namespace {

using namespace radical;
using radical::test::expect;
using radical::test::expect_eq;

void push_be32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(uint8_t(x >> 24));
    v.push_back(uint8_t(x >> 16));
    v.push_back(uint8_t(x >> 8));
    v.push_back(uint8_t(x));
}
void push_be64(std::vector<uint8_t>& v, uint64_t x) {
    push_be32(v, uint32_t(x >> 32));
    push_be32(v, uint32_t(x));
}
void push_le32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(uint8_t(x));
    v.push_back(uint8_t(x >> 8));
    v.push_back(uint8_t(x >> 16));
    v.push_back(uint8_t(x >> 24));
}

std::vector<uint8_t> build_empty_v22_serialized_file() {
    std::vector<uint8_t> meta;
    const char* ver = "6000.0.60f1";
    meta.insert(meta.end(), ver, ver + std::strlen(ver) + 1);
    push_le32(meta, 19);
    meta.push_back(0);
    push_le32(meta, 0);
    push_le32(meta, 0);
    push_le32(meta, 0);
    push_le32(meta, 0);
    push_le32(meta, 0);
    meta.push_back(0);

    const uint64_t data_offset = 48 + meta.size();
    std::vector<uint8_t> out;
    push_be32(out, 0);
    push_be32(out, 0);
    push_be32(out, 22);
    push_be32(out, 0);
    out.push_back(0);
    out.push_back(0);
    out.push_back(0);
    out.push_back(0);
    push_be32(out, uint32_t(meta.size()));
    push_be64(out, data_offset);
    push_be64(out, data_offset);
    push_be64(out, 0);
    out.insert(out.end(), meta.begin(), meta.end());
    return out;
}

bool write_bytes(const std::string& path, const std::vector<uint8_t>& bytes) {
    std::ofstream f(path, std::ios::binary);
    if (!f) return false;
    f.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
    return f.good();
}

// ---- minimal fake IL2CPP runtime ----

struct FakeClass;
struct FakeType {
    int type_enum = IL2CPP_TYPE_CLASS;
    FakeClass* klass = nullptr;
    bool byref = false;
};
struct FakeMethod {
    const char* name = "";
    FakeClass* owner = nullptr;
    std::vector<const FakeType*> params;
    std::function<Il2CppObject*(void* self, void** args)> impl;
    bool direct_void0 = false;
    bool cctor_done = true;
    Il2CppException* throw_on_direct = nullptr;
};
struct FakeField {
    const char* name = "";
    size_t offset = 0;
};
struct FakeClass {
    const char* ns = "Game";
    const char* name = "";
    const char* image_name = "Assembly-CSharp.dll";
    FakeClass* parent = nullptr;
    int32_t instance_size = 64;
    std::vector<FakeMethod> methods;
    std::vector<FakeField> fields;
};
struct FakeImage {
    const char* name = "";
};
struct FakeAssembly {
    const FakeImage* image = nullptr;
};

FakeImage g_unity_img{"UnityEngine.CoreModule.dll"};
FakeImage g_game_img{"Assembly-CSharp.dll"};
FakeImage g_mscorlib_img{"mscorlib.dll"};
FakeAssembly g_asm_arr[3] = {{&g_unity_img}, {&g_game_img}, {&g_mscorlib_img}};
const Il2CppAssembly* g_asm_ptrs[3] = {
    reinterpret_cast<const Il2CppAssembly*>(&g_asm_arr[0]),
    reinterpret_cast<const Il2CppAssembly*>(&g_asm_arr[1]),
    reinterpret_cast<const Il2CppAssembly*>(&g_asm_arr[2]),
};

std::vector<FakeClass*> g_all_classes;
std::unordered_map<const void*, FakeClass*> g_object_class;
std::vector<void*> g_gc_handles;

FakeClass* as_fake(Il2CppClass* k) { return reinterpret_cast<FakeClass*>(k); }
const FakeClass* as_fake(const Il2CppClass* k) { return reinterpret_cast<const FakeClass*>(k); }
Il2CppClass* as_il2cpp(FakeClass* k) { return reinterpret_cast<Il2CppClass*>(k); }
const FakeMethod* as_method(const MethodInfo* m) { return reinterpret_cast<const FakeMethod*>(m); }
FakeField* as_field(FieldInfo* f) { return reinterpret_cast<FakeField*>(f); }

FakeClass g_sys_object;
FakeClass g_ue_object;
FakeClass g_ue_game_object;
FakeClass g_ue_component;
FakeClass g_ue_transform;
FakeClass g_ue_rect_transform;
FakeClass g_ue_behaviour;
FakeClass g_ue_mono_behaviour;
FakeClass g_ue_scriptable_object;
FakeClass g_ue_camera;
FakeClass g_ue_audio_listener;

// Two ticker classes: one with NO OnEnable (exercises #273's fast path in awake_and_enable) and one WITH OnEnable.
FakeClass g_ticker_no_enable;
FakeClass g_ticker_with_enable;
FakeClass g_controller_script;
FakeClass g_direct_ticker;
FakeClass g_direct_thrower;
FakeClass g_direct_lazy_cctor;
int g_fake_exception_obj = 0;

void register_class(FakeClass& c, const char* ns, const char* name, const char* img, FakeClass* parent) {
    c.ns = ns;
    c.name = name;
    c.image_name = img;
    c.parent = parent;
    g_all_classes.push_back(&c);
}

void add_method(FakeClass& c, const char* name, std::function<Il2CppObject*(void*, void**)> impl) {
    FakeMethod m;
    m.name = name;
    m.owner = &c;
    m.impl = std::move(impl);
    c.methods.push_back(std::move(m));
}

bool fake_is_subclass(const FakeClass* k, const FakeClass* base) {
    for (const FakeClass* cur = k; cur; cur = cur->parent)
        if (cur == base) return true;
    return false;
}

// ---- Test scenario state ----

constexpr int kFrames = 8;
std::vector<std::string> g_fixed_log[kFrames];
std::vector<std::string> g_update_log[kFrames];
std::vector<std::string> g_late_log[kFrames];
std::vector<std::string> g_quit_log;
int g_on_enable_calls = 0;

std::unordered_map<const void*, std::string> g_wrapper_label;

// Scenario 1: disable -> compact -> re-enable preserving order (no-OnEnable and with-OnEnable)
MonoBehaviour* g_no_en_a = nullptr;
MonoBehaviour* g_no_en_b = nullptr;
MonoBehaviour* g_no_en_c = nullptr;
MonoBehaviour* g_with_en_a = nullptr;
MonoBehaviour* g_with_en_b = nullptr;
MonoBehaviour* g_with_en_c = nullptr;

// Scenario 2: out-of-order add getting sorted
MonoBehaviour* g_ooo_early = nullptr;
MonoBehaviour* g_ooo_late = nullptr;

// Scenario 3: destroy + flush pruning with no dangling pointer
MonoBehaviour* g_dest_live = nullptr;
MonoBehaviour* g_dest_deferred = nullptr;
MonoBehaviour* g_dest_immediate = nullptr;
Il2CppObject* g_timed_wrapper = nullptr;

// Scenario 4: list change during running Update dispatch
MonoBehaviour* g_mut_reenable = nullptr;
MonoBehaviour* g_mut_driver = nullptr;
MonoBehaviour* g_mut_disable = nullptr;
MonoBehaviour* g_mut_destroy = nullptr;
MonoBehaviour* g_mut_survivor = nullptr;
GameObject* g_mut_spawn_go = nullptr;
MonoBehaviour* g_mut_spawned = nullptr;

// Scenario 5: direct_void0 fast path, exception isolation, ScriptExecutionOrder, lazy cctor promotion,
// mid-Update SetActive(false), and live wrapper rebind.
MonoBehaviour* g_dir_early_seo = nullptr;
MonoBehaviour* g_dir_throw = nullptr;
MonoBehaviour* g_dir_after_throw = nullptr;
MonoBehaviour* g_dir_setactive_victim = nullptr;
MonoBehaviour* g_dir_rebind = nullptr;
MonoBehaviour* g_dir_lazy = nullptr;
int g_direct_invoke_calls = 0;
int g_runtime_invoke_lazy_calls = 0;
int g_direct_invoke_lazy_calls = 0;
std::vector<std::string> g_rebind_seen;

GameObject* make_go(const char* name, bool active = true) {
    auto* go = new GameObject();
    go->name = name;
    go->managed_class = as_il2cpp(&g_ue_game_object);
    auto* t = new Transform();
    t->managed_class = as_il2cpp(&g_ue_transform);
    go->add_component(t);
    go->set_active_self(active);
    return go;
}

// `order`: the script's execution order, set before it is enabled (it joins the tick lists when enabled, as its class's
// order is known when Unity makes it).
MonoBehaviour* attach_ticker(const char* label, FakeClass& cls, bool enabled = true, int32_t order = 0) {
    GameObject* go = make_go(label, true);
    MonoBehaviour* mb = player::create_script(go, as_il2cpp(&cls));
    if (Il2CppObject* w = managed::wrapper_of(mb)) g_wrapper_label[w] = label;
    mb->execution_order = order;
    mb->enabled = false;
    if (enabled) player::set_behaviour_enabled(mb, true);
    return mb;
}

std::string label_of(void* self) {
    auto it = g_wrapper_label.find(self);
    return it != g_wrapper_label.end() ? it->second : "?";
}

void log_phase(std::vector<std::string> (&arr)[kFrames], void* self) {
    const int f = player::state.frame_count - 1;  // the loop's frame: Time.frameCount - 1
    if (f >= 0 && f < kFrames) arr[f].push_back(label_of(self));
}

// Each group runs the same sequence in a different list. The driver re-enters SendMessage
// from OnEnable while the outer SendMessage and tick are still on the stack.
struct MutationGroup {
    FakeClass script;
    MonoBehaviour *driver, *disabled, *inactive, *deferred, *immediate, *reenabled;
    std::vector<std::string> events;
    bool nested = false;
    int passes = 0;

    void install(const char* phase) {
        register_class(script, "Test", phase, g_game_img.name, &g_ue_mono_behaviour);
        add_method(script, phase, [this](void* self, void**) -> Il2CppObject* {
            // More than one fixed step can run in a single rendered frame.
            const bool first = self == managed::wrapper_of(driver);
            if (first) ++passes;
            if (passes > 2) return nullptr;
            events.push_back(label_of(self));
            if (first && passes == 1)
                expect(player::send_message(driver->game_object, "Change", nullptr, 0), "driver receives Change");
            return nullptr;
        });
        script.methods.back().direct_void0 = true;
        add_method(script, "Change", [this](void*, void**) -> Il2CppObject* {
            events.push_back("Change");
            player::set_behaviour_enabled(disabled, false);
            player::set_active(inactive->game_object, false);
            player::destroy(deferred, 0);
            player::destroy_immediate(immediate);
            player::set_active(reenabled->game_object, false);
            nested = true;
            player::set_active(reenabled->game_object, true);
            nested = false;
            events.push_back("Return");
            return nullptr;
        });
        add_method(script, "OnEnable", [this](void* self, void**) -> Il2CppObject* {
            if (nested && self == managed::wrapper_of(reenabled)) {
                events.push_back("Enable");
                expect(player::send_message(driver->game_object, "Spawn", nullptr, 0), "nested Spawn delivered");
            }
            return nullptr;
        });
        add_method(script, "Spawn", [this](void*, void**) -> Il2CppObject* {
            events.push_back("Spawn");
            auto* added = player::add_component(make_go("Added"), as_il2cpp(&script));
            expect(added != nullptr, "nested AddComponent succeeds");
            if (added) g_wrapper_label[managed::wrapper_of(added)] = "Added";
            return nullptr;
        });
        add_method(script, "Start", [this](void* self, void**) -> Il2CppObject* {
            if (label_of(self) == "Added") events.push_back("Start");
            return nullptr;
        });
    }

    void load() {
        driver = attach_ticker("Driver", script);
        disabled = attach_ticker("Disabled", script);
        inactive = attach_ticker("Inactive", script);
        deferred = attach_ticker("Deferred", script);
        immediate = attach_ticker("Immediate", script);
        reenabled = attach_ticker("Reenabled", script);
        attach_ticker("Survivor", script);
    }
};
MutationGroup mutations[3];

void on_scene_loaded(int32_t) {
    for (auto& group : mutations) group.load();
    // Controller drives frame-by-frame mutations in FixedUpdate (before Update) and Update (mid-dispatch).
    GameObject* ctrl_go = make_go("Controller");
    MonoBehaviour* ctrl = player::create_script(ctrl_go, as_il2cpp(&g_controller_script));
    ctrl->enabled = false;
    player::set_behaviour_enabled(ctrl, true);

    // Scenario 1: 3 no-OnEnable + 3 with-OnEnable tickers in creation order.
    g_no_en_a = attach_ticker("NoEnA", g_ticker_no_enable, true);
    g_no_en_b = attach_ticker("NoEnB", g_ticker_no_enable, true);
    g_no_en_c = attach_ticker("NoEnC", g_ticker_no_enable, true);
    g_with_en_a = attach_ticker("WithEnA", g_ticker_with_enable, true);
    g_with_en_b = attach_ticker("WithEnB", g_ticker_with_enable, true);
    g_with_en_c = attach_ticker("WithEnC", g_ticker_with_enable, true);

    // Scenario 2: Early created first (lower instance_id) but starts disabled; Late starts active.
    g_ooo_early = attach_ticker("OooEarly", g_ticker_no_enable, false);
    g_ooo_late = attach_ticker("OooLate", g_ticker_no_enable, true);

    // Scenario 3: Live + deferred destroy + immediate destroy.
    g_dest_live = attach_ticker("DestLive", g_ticker_no_enable, true);
    g_dest_deferred = attach_ticker("DestDeferred", g_ticker_no_enable, true);
    g_dest_immediate = attach_ticker("DestImmediate", g_ticker_no_enable, true);
    g_timed_wrapper = managed::wrapper_of(attach_ticker("Timed", g_ticker_no_enable));

    // Scenario 4: ReEnable has LOWER instance_id than MutDriver (starts active on frame 0, disabled on frame 1,
    // then re-enabled mid-Update on frame 4 to test out-of-order re-insert during iteration).
    g_mut_reenable = attach_ticker("MutReEnable", g_ticker_no_enable, true);
    g_mut_driver = attach_ticker("MutDriver", g_ticker_no_enable, true);
    g_mut_disable = attach_ticker("MutDisable", g_ticker_no_enable, true);
    g_mut_destroy = attach_ticker("MutDestroy", g_ticker_no_enable, true);
    g_mut_survivor = attach_ticker("MutSurvivor", g_ticker_no_enable, true);
    g_mut_spawn_go = make_go("MutSpawned", true);

    // Scenario 5: ScriptExecutionOrder + direct_void0 + exception isolation + SetActive(false) + rebind + lazy cctor.
    g_dir_throw = attach_ticker("DirThrow", g_direct_thrower, true);
    g_dir_after_throw = attach_ticker("DirAfterThrow", g_direct_ticker, true, 5);
    g_dir_setactive_victim = attach_ticker("DirVictim", g_direct_ticker, true);
    g_dir_rebind = attach_ticker("DirRebind", g_direct_ticker, true);
    g_dir_lazy = attach_ticker("DirLazy", g_direct_lazy_cctor, true);
    // Created AFTER DirThrow/DirAfterThrow, but negative execution_order must run it FIRST.
    g_dir_early_seo = attach_ticker("DirSeoEarly", g_direct_ticker, true, -10);
}

void on_controller_fixed_update() {
    const int f = player::state.frame_count - 1;  // the loop's frame: Time.frameCount - 1
    // Frame 1: disable NoEnB, WithEnB, MutReEnable (compacted out over frames 1-2).
    if (f == 1) {
        player::set_behaviour_enabled(g_no_en_b, false);
        player::set_behaviour_enabled(g_with_en_b, false);
        player::set_behaviour_enabled(g_mut_reenable, false);
        // Scenario 2: enable OooEarly out-of-order after OooLate is already in the tick list.
        player::set_behaviour_enabled(g_ooo_early, true);
        // Scenario 3: destroy deferred and immediate victims.
        player::destroy(g_dest_deferred, 0.0f);
        player::destroy_immediate(g_dest_immediate);
        auto destroy = test::test_icall<void (*)(Il2CppObject*, float)>(
            "UnityEngine.Object::Destroy(UnityEngine.Object,System.Single)");
        if (destroy) destroy(g_timed_wrapper, 2.5f * player::state.fixed_delta_time);
    }
    // Frame 3: re-enable NoEnB (no-OnEnable fast path!) and WithEnB after compaction.
    if (f == 3) {
        player::set_behaviour_enabled(g_no_en_b, true);
        player::set_behaviour_enabled(g_with_en_b, true);
        // Scenario 5: rebind g_dir_rebind's live wrapper to a brand-new managed object.
        Il2CppObject* fresh = il2cpp::il2cpp_object_new(as_il2cpp(&g_direct_ticker));
        g_wrapper_label[fresh] = "DirRebindNew";
        managed::bind_wrapper(g_dir_rebind, fresh);
    }
}

void on_ticker_update(void* self) {
    log_phase(g_update_log, self);
    // Scenario 4: on frame 4, MutDriver mutates the active Update list mid-dispatch.
    if ((player::state.frame_count - 1) == 4 && label_of(self) == "MutDriver") {
        player::set_behaviour_enabled(g_mut_disable, false);
        player::destroy_immediate(g_mut_destroy);
        player::set_behaviour_enabled(g_mut_reenable, true);
        g_mut_spawned = player::create_script(g_mut_spawn_go, as_il2cpp(&g_ticker_no_enable));
        if (Il2CppObject* w = managed::wrapper_of(g_mut_spawned)) g_wrapper_label[w] = "MutSpawned";
        g_mut_spawned->enabled = false;
        player::set_behaviour_enabled(g_mut_spawned, true);
    }
}

std::vector<std::string> filter_prefix(const std::vector<std::string>& v, const char* prefix) {
    std::vector<std::string> out;
    const size_t n = std::strlen(prefix);
    for (const std::string& s : v)
        if (s.compare(0, n, prefix) == 0) out.push_back(s);
    return out;
}

std::string join(const std::vector<std::string>& v) {
    std::string out;
    for (size_t i = 0; i < v.size(); i++) {
        if (i) out += ",";
        out += v[i];
    }
    return out;
}

void install_fake_runtime() {
    register_class(g_sys_object, "System", "Object", "mscorlib.dll", nullptr);
    register_class(g_ue_object, "UnityEngine", "Object", "UnityEngine.CoreModule.dll", &g_sys_object);
    register_class(g_ue_game_object, "UnityEngine", "GameObject", "UnityEngine.CoreModule.dll", &g_ue_object);
    register_class(g_ue_component, "UnityEngine", "Component", "UnityEngine.CoreModule.dll", &g_ue_object);
    register_class(g_ue_transform, "UnityEngine", "Transform", "UnityEngine.CoreModule.dll", &g_ue_component);
    register_class(g_ue_rect_transform, "UnityEngine", "RectTransform", "UnityEngine.CoreModule.dll", &g_ue_transform);
    register_class(g_ue_behaviour, "UnityEngine", "Behaviour", "UnityEngine.CoreModule.dll", &g_ue_component);
    register_class(g_ue_mono_behaviour, "UnityEngine", "MonoBehaviour", "UnityEngine.CoreModule.dll", &g_ue_behaviour);
    register_class(g_ue_scriptable_object, "UnityEngine", "ScriptableObject", "UnityEngine.CoreModule.dll", &g_ue_object);
    register_class(g_ue_camera, "UnityEngine", "Camera", "UnityEngine.CoreModule.dll", &g_ue_behaviour);
    register_class(g_ue_audio_listener, "UnityEngine", "AudioListener", "UnityEngine.CoreModule.dll", &g_ue_behaviour);

    mutations[0].install("FixedUpdate");
    mutations[1].install("Update");
    mutations[2].install("LateUpdate");

    g_ue_object.fields.push_back({"m_CachedPtr", 16});

    register_class(g_ticker_no_enable, "Game", "TickerNoEnable", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
    add_method(g_ticker_no_enable, "FixedUpdate", [](void* self, void**) -> Il2CppObject* {
        log_phase(g_fixed_log, self);
        return nullptr;
    });
    add_method(g_ticker_no_enable, "Update", [](void* self, void**) -> Il2CppObject* {
        on_ticker_update(self);
        return nullptr;
    });
    add_method(g_ticker_no_enable, "LateUpdate", [](void* self, void**) -> Il2CppObject* {
        log_phase(g_late_log, self);
        return nullptr;
    });

    register_class(g_ticker_with_enable, "Game", "TickerWithEnable", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
    add_method(g_ticker_with_enable, "OnEnable", [](void*, void**) -> Il2CppObject* {
        g_on_enable_calls++;
        return nullptr;
    });
    add_method(g_ticker_with_enable, "FixedUpdate", [](void* self, void**) -> Il2CppObject* {
        log_phase(g_fixed_log, self);
        return nullptr;
    });
    add_method(g_ticker_with_enable, "Update", [](void* self, void**) -> Il2CppObject* {
        log_phase(g_update_log, self);
        return nullptr;
    });
    add_method(g_ticker_with_enable, "LateUpdate", [](void* self, void**) -> Il2CppObject* {
        log_phase(g_late_log, self);
        return nullptr;
    });
    add_method(g_ticker_with_enable, "OnApplicationQuit", [](void* self, void**) -> Il2CppObject* {
        g_quit_log.push_back(label_of(self));
        if (self == managed::wrapper_of(g_with_en_a)) {
            player::destroy_immediate(g_with_en_b);
            attach_ticker("NewDuringQuit", g_ticker_with_enable, false);
            auto set_int = test::test_icall<bool (*)(managed::ManagedSpanWrapper*, int32_t)>(
                "UnityEngine.PlayerPrefs::TrySetInt_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,System.Int32)");
            char16_t key[] = u"quit";
            managed::ManagedSpanWrapper span{key, 4};
            if (set_int) set_int(&span, player::state.frame_count);
        }
        return nullptr;
    });

    register_class(g_controller_script, "Game", "Controller", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
    add_method(g_controller_script, "FixedUpdate", [](void*, void**) -> Il2CppObject* {
        on_controller_fixed_update();
        return nullptr;
    });

    register_class(g_direct_ticker, "Game", "DirectTicker", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
    add_method(g_direct_ticker, "Update", [](void* self, void**) -> Il2CppObject* {
        const std::string lbl = label_of(self);
        log_phase(g_update_log, self);
        if (lbl == "DirRebind" || lbl == "DirRebindNew") g_rebind_seen.push_back(lbl);
        // On frame 2, DirSeoEarly deactivates DirVictim's GameObject mid-Update; DirVictim must be skipped immediately.
        if ((player::state.frame_count - 1) == 2 && lbl == "DirSeoEarly") {
            player::set_active(g_dir_setactive_victim->game_object, false);
        }
        return nullptr;
    });
    g_direct_ticker.methods.back().direct_void0 = true;

    register_class(g_direct_thrower, "Game", "DirectThrower", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
    add_method(g_direct_thrower, "Update", [](void* self, void**) -> Il2CppObject* {
        log_phase(g_update_log, self);
        return nullptr;
    });
    g_direct_thrower.methods.back().direct_void0 = true;
    g_direct_thrower.methods.back().throw_on_direct = reinterpret_cast<Il2CppException*>(&g_fake_exception_obj);

    register_class(g_direct_lazy_cctor, "Game", "DirectLazyCctor", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
    add_method(g_direct_lazy_cctor, "Update", [](void* self, void**) -> Il2CppObject* {
        log_phase(g_update_log, self);
        return nullptr;
    });
    g_direct_lazy_cctor.methods.back().direct_void0 = true;
    g_direct_lazy_cctor.methods.back().cctor_done = false;

    il2cpp::il2cpp_domain_get = []() -> Il2CppDomain* {
        static int d = 0;
        return reinterpret_cast<Il2CppDomain*>(&d);
    };
    il2cpp::il2cpp_domain_get_assemblies = [](const Il2CppDomain*, size_t* size) -> const Il2CppAssembly** {
        if (size) *size = 3;
        return g_asm_ptrs;
    };
    il2cpp::il2cpp_assembly_get_image = [](const Il2CppAssembly* a) -> const Il2CppImage* {
        return reinterpret_cast<const Il2CppImage*>(reinterpret_cast<const FakeAssembly*>(a)->image);
    };
    il2cpp::il2cpp_image_get_name = [](const Il2CppImage* img) -> const char* {
        return img ? reinterpret_cast<const FakeImage*>(img)->name : "";
    };
    il2cpp::il2cpp_class_from_name = [](const Il2CppImage* img, const char* ns, const char* name) -> Il2CppClass* {
        const char* iname = reinterpret_cast<const FakeImage*>(img)->name;
        for (FakeClass* c : g_all_classes)
            if (std::strcmp(c->image_name, iname) == 0 && std::strcmp(c->ns, ns) == 0 &&
                std::strcmp(c->name, name) == 0)
                return as_il2cpp(c);
        return nullptr;
    };
    il2cpp::il2cpp_class_get_name = [](Il2CppClass* k) -> const char* { return k ? as_fake(k)->name : ""; };
    il2cpp::il2cpp_class_get_namespace = [](Il2CppClass* k) -> const char* { return k ? as_fake(k)->ns : ""; };
    il2cpp::il2cpp_class_get_declaring_type = [](Il2CppClass*) -> Il2CppClass* { return nullptr; };
    il2cpp::il2cpp_class_get_parent = [](Il2CppClass* k) -> Il2CppClass* {
        return k ? as_il2cpp(as_fake(k)->parent) : nullptr;
    };
    il2cpp::il2cpp_class_from_type = [](const Il2CppType* t) -> Il2CppClass* {
        return t ? as_il2cpp(reinterpret_cast<const FakeType*>(t)->klass) : nullptr;
    };
    il2cpp::il2cpp_class_get_image = [](Il2CppClass* k) -> const Il2CppImage* {
        if (!k) return nullptr;
        const char* n = as_fake(k)->image_name;
        if (std::strcmp(n, g_unity_img.name) == 0) return reinterpret_cast<const Il2CppImage*>(&g_unity_img);
        if (std::strcmp(n, g_mscorlib_img.name) == 0) return reinterpret_cast<const Il2CppImage*>(&g_mscorlib_img);
        return reinterpret_cast<const Il2CppImage*>(&g_game_img);
    };
    il2cpp::il2cpp_class_is_subclass_of = [](Il2CppClass* k, Il2CppClass* base, bool) -> bool {
        return fake_is_subclass(as_fake(k), as_fake(base));
    };
    il2cpp::il2cpp_class_instance_size = [](Il2CppClass* k) -> int32_t {
        return k ? as_fake(k)->instance_size : 16;
    };
    il2cpp::il2cpp_class_get_methods = [](Il2CppClass* k, void** iter) -> const MethodInfo* {
        const uintptr_t i = reinterpret_cast<uintptr_t>(*iter);
        if (!k || i >= as_fake(k)->methods.size()) return nullptr;
        *iter = reinterpret_cast<void*>(i + 1);
        return reinterpret_cast<const MethodInfo*>(&as_fake(k)->methods[i]);
    };
    il2cpp::il2cpp_class_get_method_from_name = [](Il2CppClass* k, const char* name, int argc) -> const MethodInfo* {
        if (!k) return nullptr;
        for (FakeMethod& m : as_fake(k)->methods)
            if (std::strcmp(m.name, name) == 0 && (argc < 0 || int(m.params.size()) == argc))
                return reinterpret_cast<const MethodInfo*>(&m);
        return nullptr;
    };
    il2cpp::il2cpp_class_get_fields = [](Il2CppClass* k, void** iter) -> FieldInfo* {
        const uintptr_t i = reinterpret_cast<uintptr_t>(*iter);
        if (!k || i >= as_fake(k)->fields.size()) return nullptr;
        *iter = reinterpret_cast<void*>(i + 1);
        return reinterpret_cast<FieldInfo*>(&as_fake(k)->fields[i]);
    };
    il2cpp::il2cpp_class_get_field_from_name = [](Il2CppClass* k, const char* name) -> FieldInfo* {
        if (!k) return nullptr;
        for (FakeField& f : as_fake(k)->fields)
            if (std::strcmp(f.name, name) == 0) return reinterpret_cast<FieldInfo*>(&f);
        return nullptr;
    };
    il2cpp::il2cpp_field_get_name = [](FieldInfo* f) -> const char* { return f ? as_field(f)->name : ""; };
    il2cpp::il2cpp_field_get_offset = [](FieldInfo* f) -> size_t { return f ? as_field(f)->offset : 0; };
    il2cpp::il2cpp_field_get_flags = [](FieldInfo*) -> int { return 0; };
    il2cpp::il2cpp_field_get_type = [](FieldInfo*) -> const Il2CppType* { return nullptr; };
    il2cpp::il2cpp_type_get_type = [](const Il2CppType* t) -> int {
        return t ? reinterpret_cast<const FakeType*>(t)->type_enum : IL2CPP_TYPE_CLASS;
    };
    il2cpp::il2cpp_type_is_byref = [](const Il2CppType* t) -> bool {
        return t && reinterpret_cast<const FakeType*>(t)->byref;
    };
    il2cpp::il2cpp_type_get_name = [](const Il2CppType*) -> char* {
        char* s = static_cast<char*>(std::malloc(2));
        s[0] = '?';
        s[1] = 0;
        return s;
    };
    il2cpp::il2cpp_free = [](void* p) { std::free(p); };
    il2cpp::il2cpp_method_get_name = [](const MethodInfo* m) -> const char* { return m ? as_method(m)->name : ""; };
    il2cpp::il2cpp_method_get_class = [](const MethodInfo* m) -> Il2CppClass* {
        return m ? as_il2cpp(as_method(m)->owner) : nullptr;
    };
    il2cpp::il2cpp_method_get_param_count = [](const MethodInfo* m) -> uint32_t {
        return m ? uint32_t(as_method(m)->params.size()) : 0;
    };
    il2cpp::il2cpp_method_get_param = [](const MethodInfo* m, uint32_t i) -> const Il2CppType* {
        return reinterpret_cast<const Il2CppType*>(as_method(m)->params[i]);
    };
    il2cpp::il2cpp_method_is_instance = [](const MethodInfo*) -> bool { return true; };
    il2cpp::il2cpp_object_new = [](const Il2CppClass* k) -> Il2CppObject* {
        const size_t sz = (k && as_fake(k)->instance_size > 0) ? size_t(as_fake(k)->instance_size) : 64;
        void* o = std::calloc(1, sz);
        g_object_class[o] = const_cast<FakeClass*>(as_fake(k));
        return static_cast<Il2CppObject*>(o);
    };
    il2cpp::il2cpp_object_get_class = [](Il2CppObject* o) -> Il2CppClass* {
        auto it = g_object_class.find(o);
        return it == g_object_class.end() ? nullptr : as_il2cpp(it->second);
    };
    il2cpp::il2cpp_gc_alloc_fixed = [](size_t sz) -> void* { return std::calloc(1, sz); };
    il2cpp::il2cpp_gc_wbarrier_set_field = [](Il2CppObject*, void** target, void* value) { *target = value; };
    il2cpp::il2cpp_gchandle_new = [](Il2CppObject* obj, bool) -> void* {
        g_gc_handles.push_back(obj);
        return reinterpret_cast<void*>(g_gc_handles.size());
    };
    il2cpp::il2cpp_gchandle_free = [](void* h) {
        const size_t idx = reinterpret_cast<size_t>(h);
        if (idx > 0 && idx <= g_gc_handles.size()) g_gc_handles[idx - 1] = nullptr;
    };
    il2cpp::il2cpp_format_exception = [](const Il2CppException*, char* buf, int sz) {
        if (buf && sz > 0) std::snprintf(buf, size_t(sz), "SyntheticException");
    };
    il2cpp::il2cpp_format_stack_trace = [](const Il2CppException*, char* buf, int sz) {
        if (buf && sz > 0) buf[0] = '\0';
    };
    il2cpp::il2cpp_runtime_invoke = [](const MethodInfo* m, void* obj, void** args,
                                       Il2CppException** exc) -> Il2CppObject* {
        if (exc) *exc = nullptr;
        auto* fm = const_cast<FakeMethod*>(as_method(m));
        if (fm && fm->owner == &g_direct_lazy_cctor) {
            g_runtime_invoke_lazy_calls++;
            fm->cctor_done = true;
        }
        return (fm && fm->impl) ? fm->impl(obj, args) : nullptr;
    };
    il2cpp::radical_method_direct_void0 = [](const MethodInfo* m) -> void* {
        const FakeMethod* fm = as_method(m);
        if (!fm || !fm->direct_void0 || !fm->cctor_done) return nullptr;
        return const_cast<FakeMethod*>(fm);
    };
    il2cpp::radical_invoke_direct_void0 = [](void* fn, Il2CppObject* self) -> Il2CppException* {
        const auto* fm = static_cast<const FakeMethod*>(fn);
        g_direct_invoke_calls++;
        if (fm->owner == &g_direct_lazy_cctor) g_direct_invoke_lazy_calls++;
        if (fm->impl) fm->impl(self, nullptr);
        return fm->throw_on_direct;
    };

    expect(managed::init(), "managed::init succeeds with fake IL2CPP table");
}

#include "tick_dispatch_bench.h"

}  // namespace

RADICAL_TEST_MAIN(int argc, char** argv) {
    const bool bench = argc == 2;
    if (bench) {
        radical::test::set_env("RADICAL_PROFILE", "0");
        profile::set_main_thread();
        setup_benchmark(argv[1]);
    }
    radical::test::set_env("RADICAL_FIXED_DT", "1");
    radical::test::set_env("RADICAL_AUDIO", "null");
    radical::test::set_env("RADICAL_WINDOW", "hidden");

    install_fake_runtime();

    radical::test::TempDir tmp("tick_dispatch_test");
    const std::vector<uint8_t> empty_sf = build_empty_v22_serialized_file();
    expect(write_bytes((tmp.path() / "globalgamemanagers").string(), empty_sf), "wrote synthetic globalgamemanagers");
    expect(write_bytes((tmp.path() / "level0").string(), empty_sf), "wrote synthetic level0");
    expect(assets::open(tmp.string(), ""), "assets::open opens synthetic empty scene");

    player::set_scene_loaded_observer_for_test(bench ? load_benchmark : on_scene_loaded);
    player::Options opts;
    opts.frames = bench ? kBenchFrames : kFrames;
    opts.data_dir = tmp.string();
    opts.work_dir = tmp.string();
    opts.sandbox_dir = tmp.string();
    opts.report_path = (tmp.path() / "icall-report.txt").string();
    player::state.prefs_path = (tmp.path() / "prefs.txt").string();
    const int rc = player::run(opts);
    player::set_scene_loaded_observer_for_test(nullptr);
    expect_eq(rc, 0, "player::run completed deterministic frames");
    if (bench) return report_benchmark(argv[1]);

    for (const auto& group : mutations)
        expect_eq(join(group.events),
                  std::string("Driver,Change,Enable,Spawn,Return,Survivor,Start,Driver,Survivor,Reenabled,Added"),
                  group.script.name);

    // 1. Disable -> compact -> re-enable: the script goes to the end (both no-OnEnable fast path and with-OnEnable).
    expect_eq(join(filter_prefix(g_update_log[0], "NoEn")), std::string("NoEnA,NoEnB,NoEnC"),
              "frame 0 no-OnEnable Update order");
    expect_eq(join(filter_prefix(g_update_log[1], "NoEn")), std::string("NoEnA,NoEnC"),
              "frame 1 disabled no-OnEnable skipped");
    expect_eq(join(filter_prefix(g_update_log[2], "NoEn")), std::string("NoEnA,NoEnC"),
              "frame 2 disabled no-OnEnable stays compacted out");
    expect_eq(join(filter_prefix(g_update_log[3], "NoEn")), std::string("NoEnA,NoEnC,NoEnB"),
              "frame 3 re-enabled no-OnEnable (fast path) resumes Update at the end");
    expect_eq(join(filter_prefix(g_fixed_log[4], "NoEn")), std::string("NoEnA,NoEnC,NoEnB"),
              "frame 4 re-enabled no-OnEnable resumes FixedUpdate at the end");
    expect_eq(join(filter_prefix(g_late_log[3], "NoEn")), std::string("NoEnA,NoEnC,NoEnB"),
              "frame 3 re-enabled no-OnEnable resumes LateUpdate at the end");

    expect_eq(join(filter_prefix(g_update_log[0], "WithEn")), std::string("WithEnA,WithEnB,WithEnC"),
              "frame 0 with-OnEnable Update order");
    expect_eq(join(filter_prefix(g_update_log[2], "WithEn")), std::string("WithEnA,WithEnC"),
              "frame 2 disabled with-OnEnable compacted out");
    expect_eq(join(filter_prefix(g_update_log[3], "WithEn")), std::string("WithEnA,WithEnC,WithEnB"),
              "frame 3 re-enabled with-OnEnable resumes Update at the end");
    expect_eq(join(filter_prefix(g_late_log[3], "WithEn")), std::string("WithEnA,WithEnC,WithEnB"),
              "frame 3 re-enabled with-OnEnable resumes LateUpdate at the end");
    expect_eq(g_on_enable_calls, 4, "OnEnable fired 3 times at boot + 1 time on re-enable");

    // 2. Made first, enabled later (OooEarly has the lower instance_id; enabled on frame 1): it runs after OooLate.
    expect_eq(join(filter_prefix(g_update_log[0], "Ooo")), std::string("OooLate"),
              "frame 0 only OooLate runs before OooEarly is enabled");
    // OooEarly is enabled in frame 1's FixedUpdate and starts after that step: from frame 2 it runs after OooLate.
    expect_eq(join(filter_prefix(g_update_log[2], "Ooo")), std::string("OooLate,OooEarly"),
              "frame 2 out-of-order add OooEarly runs after OooLate in Update");
    expect_eq(join(filter_prefix(g_fixed_log[2], "Ooo")), std::string("OooLate,OooEarly"),
              "frame 2 out-of-order add OooEarly runs after OooLate in FixedUpdate");
    expect_eq(join(filter_prefix(g_late_log[2], "Ooo")), std::string("OooLate,OooEarly"),
              "frame 2 out-of-order add OooEarly runs after OooLate in LateUpdate");

    // 3. Destroy (deferred + immediate) then flush pruning with no dangling pointers across subsequent frames.
    expect_eq(join(filter_prefix(g_update_log[0], "Dest")), std::string("DestLive,DestDeferred,DestImmediate"),
              "frame 0 all 3 destroy-test scripts tick");
    // Unity (destroy-timing conformance probe): Destroy disables the scripts at once, so the deferred victim, destroyed
    // in frame 1's FixedUpdate, gets no Update that frame either; it is destroyed after that step's delayed calls.
    expect_eq(join(filter_prefix(g_update_log[1], "Dest")), std::string("DestLive"),
              "frame 1 both DestroyImmediate and deferred Destroy skip the frame's Update");
    expect_eq(join(filter_prefix(g_fixed_log[1], "Dest")), std::string("DestLive"),
              "frame 1 deferred Destroy (from an earlier FixedUpdate) skips its own FixedUpdate after the call");
    expect_eq(join(filter_prefix(g_update_log[2], "Dest")), std::string("DestLive"),
              "frame 2 deferred Destroy pruned after its destroy point");
    expect_eq(join(filter_prefix(g_update_log[5], "Dest")), std::string("DestLive"),
              "frame 5 only DestLive remains after flush and compaction with no dangling pointers");
    expect_eq(join(filter_prefix(g_update_log[3], "Timed")), std::string("Timed"),
              "direct Destroy keeps the component ticking before its deadline");
    expect(filter_prefix(g_update_log[4], "Timed").empty() && !managed::cached_ptr(g_timed_wrapper),
           "direct Destroy retires the component once its delay expires");

    // 4. List change during running Update dispatch (frame 4).
    // On frame 4: MutDriver disables MutDisable, destroys MutDestroy immediately, re-enables MutReEnable, and spawns MutSpawned.
    // MutDisable and MutDestroy must NOT run on frame 4; MutSurvivor must still run on frame 4!
    expect_eq(join(filter_prefix(g_update_log[4], "Mut")), std::string("MutDriver,MutSurvivor"),
              "frame 4 mid-Update disable/destroy skips targets while remaining live script still ticks");
    // On frame 5: MutDriver, MutSurvivor, then MutReEnable and MutSpawned in the order frame 4 enabled them.
    expect_eq(join(filter_prefix(g_update_log[5], "Mut")), std::string("MutDriver,MutSurvivor,MutReEnable,MutSpawned"),
              "frame 5 mid-dispatch re-enable and spawn converge to enable order in Update");
    expect_eq(join(filter_prefix(g_fixed_log[5], "Mut")), std::string("MutDriver,MutSurvivor,MutReEnable,MutSpawned"),
              "frame 5 mid-dispatch re-enable and spawn converge to enable order in FixedUpdate");
    expect_eq(join(filter_prefix(g_late_log[5], "Mut")), std::string("MutDriver,MutSurvivor,MutReEnable,MutSpawned"),
              "frame 5 mid-dispatch re-enable and spawn converge to enable order in LateUpdate");

    // 5. Direct void0 dispatch, ScriptExecutionOrder, exception isolation, SetActive(false) mid-Update,
    // lazy cctor promotion, and wrapper rebind invalidation.
    expect(g_direct_invoke_calls > 0, "direct_void0 fast path invoked Update callbacks directly");
    // Frame 0: DirSeoEarly (-10) runs before default-order DirThrow/DirVictim/DirRebind/DirLazy, and DirAfterThrow (+5)
    // still runs AFTER DirThrow throws an exception!
    expect_eq(join(filter_prefix(g_update_log[0], "Dir")),
              std::string("DirSeoEarly,DirThrow,DirVictim,DirRebind,DirLazy,DirAfterThrow"),
              "frame 0 direct_void0 preserves ScriptExecutionOrder and continues past throwing Update");
    // Frame 2: DirSeoEarly calls SetActive(false) on DirVictim mid-Update -> DirVictim skipped in same frame.
    expect_eq(join(filter_prefix(g_update_log[2], "Dir")),
              std::string("DirSeoEarly,DirThrow,DirRebind,DirLazy,DirAfterThrow"),
              "frame 2 mid-Update SetActive(false) skips deactivated sibling immediately");
    // Frame 3+: DirRebind was rebound in frame 3 FixedUpdate -> must receive new wrapper on frame 3+.
    expect_eq(join(filter_prefix(g_update_log[3], "Dir")),
              std::string("DirSeoEarly,DirThrow,DirRebindNew,DirLazy,DirAfterThrow"),
              "frame 3 wrapper rebind invalidates cached DispatchEntry::wrapper");
    expect_eq(g_runtime_invoke_lazy_calls, 1,
              "lazy-cctor direct_void0 script runs first call through il2cpp_runtime_invoke");
    expect_eq(g_direct_invoke_lazy_calls, kFrames - 1,
              "lazy-cctor direct_void0 script promotes to direct invoke on all subsequent frames");
    expect(!managed::exceptions().empty() && managed::exceptions()[0].count == kFrames,
           "exceptions thrown on direct_void0 path are recorded every frame");

    // 6. A bounded run ends with one quit pass. Its snapshot skips a destroyed receiver and excludes new ones.
    expect_eq(join(g_quit_log), std::string("WithEnA,WithEnC"), "bounded quit survives receiver changes");
    std::string saved;
    std::ifstream prefs(player::state.prefs_path);
    std::getline(prefs, saved);
    expect_eq(saved, "i quit " + std::to_string(kFrames + 1), "shutdown saves PlayerPrefs written during quit");

    return radical::test::summary("tick_dispatch");
}

// Headless tests of MonoBehaviour coroutines and Invoke scheduling through the real player::run frame loop,
// with a minimal fake IL2CPP table and a synthetic empty scene in TempDir (RADICAL_FIXED_DT=1, RADICAL_AUDIO=null):
// - synchronous first MoveNext inside StartCoroutine, yield return null (next frame), WaitForSeconds (scaled time
//   and timeScale==0 pause), WaitForFixedUpdate (resumes inside FixedUpdate, pauses at timeScale==0),
//   WaitForEndOfFrame (resumes same frame after LateUpdate);
// - StartCoroutine returns null for a coroutine that ends in its first MoveNext, as Unity's does;
// - SendMessage to a method returning IEnumerator runs it as a coroutine;
// - nested IEnumerator and yield return Coroutine (waiting on a child coroutine);
// - StopCoroutine (by handle, by IEnumerator, by method name, cross-owner isolation) and StopAllCoroutines
//   (sibling-component isolation);
// - Invoke, InvokeRepeating, CancelInvoke (all / by name / same-frame batch cancellation), IsInvoking,
//   and Invoke continuing on disabled MonoBehaviours and inactive GameObjects (Unity contract);
// - teardown: disabling a MonoBehaviour keeps coroutines alive, deactivating its GameObject stops coroutines
//   immediately (even if reactivated same frame), StartCoroutine on inactive GameObject fails while on disabled
//   MonoBehaviour on active GameObject succeeds, and Destroy/DestroyImmediate stop both coroutines and invokes.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "assets/assets.h"
#include "core/object.h"
#include "test_env.h"
#include "player/player.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"
#include "test_assert.h"
#include "test_runner.h"

namespace {

using namespace radical;
using radical::test::expect;
using radical::test::expect_eq;
using radical::test::expect_near;
using radical::test::test_icall;

// ---- minimal synthetic empty format-22 SerializedFile builder (for assets::open + player::run) ----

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
    push_le32(meta, 19);  // target_platform = StandaloneWindows64
    meta.push_back(0);    // enable_type_tree = false
    push_le32(meta, 0);   // type_count
    push_le32(meta, 0);   // object_count
    push_le32(meta, 0);   // script_count
    push_le32(meta, 0);   // external_count
    push_le32(meta, 0);   // ref_type_count
    meta.push_back(0);    // user_info = ""

    const uint64_t data_offset = 48 + meta.size();
    std::vector<uint8_t> out;
    push_be32(out, 0);
    push_be32(out, 0);
    push_be32(out, 22);
    push_be32(out, 0);
    out.push_back(0);  // little-endian metadata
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
    const FakeType* ret = nullptr;  // null: void
    uint8_t direct_kind = 0;        // 0=thunk, 2=bool0, 3=obj0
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
    bool is_valuetype = false;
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
FakeClass g_sys_ienumerator;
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
FakeClass g_ue_coroutine;
FakeClass g_ue_wait_for_seconds;
FakeClass g_ue_wait_for_fixed;
FakeClass g_ue_wait_for_eof;
FakeClass g_ue_custom_yield;
FakeClass g_script_enumerator;
FakeClass g_struct_enumerator;
FakeClass g_lazy_cctor_enumerator;
FakeClass g_throwing_movenext_enumerator;
FakeClass g_throwing_current_enumerator;
FakeClass g_custom_wait_yield;
FakeClass g_driver_script;
FakeClass g_worker_script;

int g_fake_coro_exc_move = 0;
int g_fake_coro_exc_cur = 0;

// Counters for direct bool0/obj0, boxed struct fallback, lazy .cctor, CustomYield, phase hoisting & re-entrancy.
int g_direct_bool0_calls = 0;
int g_direct_obj0_calls = 0;
int g_script_enum_fallback_calls = 0;
int g_struct_enum_steps = 0;
int g_struct_enum_direct_calls = 0;
int g_lazy_fallback_move = 0;
int g_lazy_direct_move = 0;
int g_lazy_direct_cur = 0;
int g_custom_yield_direct_calls = 0;
bool g_custom_yield_resumed = false;
int g_throw_move_after = 0;
int g_throw_cur_steps = 0;
std::string g_phase_after_hijack;
std::string g_phase_after_clean;
int g_reentrant_coro_child_ticks = 0;
int g_reentrant_invoke_a = 0;
int g_reentrant_invoke_b = 0;
int g_reentrant_invoke_c = 0;
int g_reentrant_invoke_d = 0;

struct FakeBoxedBool {
    uint8_t header[16];
    uint8_t value;
};
FakeBoxedBool g_box_true{{}, 1};
FakeBoxedBool g_box_false{{}, 0};

struct FakeCoroutineObj {
    uint8_t header[16];
    intptr_t m_Ptr;
};

struct FakeWaitForSeconds {
    uint8_t header[16];
    float m_Seconds;
};

struct FakeYieldMarker {
    uint8_t header[16];
};

// Scriptable C++ state-machine enumerator exposed as a fake IEnumerator object.
struct FakeEnumerator {
    uint8_t header[16];
    int step = 0;
    Il2CppObject* current = nullptr;
    std::function<bool(FakeEnumerator&)> move_next;
};

std::vector<std::unique_ptr<FakeEnumerator>> g_enumerator_pool;
std::vector<std::unique_ptr<FakeWaitForSeconds>> g_wfs_pool;
std::vector<std::unique_ptr<FakeYieldMarker>> g_marker_pool;

Il2CppObject* make_wait_for_seconds(float secs) {
    auto p = std::make_unique<FakeWaitForSeconds>();
    p->m_Seconds = secs;
    g_object_class[p.get()] = &g_ue_wait_for_seconds;
    Il2CppObject* out = reinterpret_cast<Il2CppObject*>(p.get());
    g_wfs_pool.push_back(std::move(p));
    return out;
}

Il2CppObject* make_wait_for_fixed() {
    auto p = std::make_unique<FakeYieldMarker>();
    g_object_class[p.get()] = &g_ue_wait_for_fixed;
    Il2CppObject* out = reinterpret_cast<Il2CppObject*>(p.get());
    g_marker_pool.push_back(std::move(p));
    return out;
}

Il2CppObject* make_wait_for_eof() {
    auto p = std::make_unique<FakeYieldMarker>();
    g_object_class[p.get()] = &g_ue_wait_for_eof;
    Il2CppObject* out = reinterpret_cast<Il2CppObject*>(p.get());
    g_marker_pool.push_back(std::move(p));
    return out;
}

Il2CppObject* make_enumerator_of(FakeClass& cls, std::function<bool(FakeEnumerator&)> fn) {
    auto p = std::make_unique<FakeEnumerator>();
    p->move_next = std::move(fn);
    g_object_class[p.get()] = &cls;
    Il2CppObject* out = reinterpret_cast<Il2CppObject*>(p.get());
    g_enumerator_pool.push_back(std::move(p));
    return out;
}

Il2CppObject* make_enumerator(std::function<bool(FakeEnumerator&)> fn) {
    return make_enumerator_of(g_script_enumerator, std::move(fn));
}

intptr_t coroutine_handle_ptr(Il2CppObject* coro) {
    return coro ? reinterpret_cast<FakeCoroutineObj*>(coro)->m_Ptr : 0;
}

// Unity 2020 direct calls. Keep the fake Coroutine.m_Ptr offset distinct from Object.m_CachedPtr (0).
struct DirectCoroutines {
    bool (*is_script)(Il2CppObject*) = test_icall<decltype(is_script)>(
        "UnityEngine.MonoBehaviour::IsObjectMonoBehaviour(UnityEngine.Object)");
    Il2CppObject* (*start)(Il2CppObject*, Il2CppObject*) = test_icall<decltype(start)>(
        "UnityEngine.MonoBehaviour::StartCoroutineManaged2(System.Collections.IEnumerator)");
    Il2CppObject* (*start_name)(Il2CppObject*, Il2CppString*, Il2CppObject*) = test_icall<decltype(start_name)>(
        "UnityEngine.MonoBehaviour::StartCoroutineManaged(System.String,System.Object)");
    void (*stop)(Il2CppObject*, Il2CppObject*) = test_icall<decltype(stop)>(
        "UnityEngine.MonoBehaviour::StopCoroutineManaged(UnityEngine.Coroutine)");
    void (*stop_enum)(Il2CppObject*, Il2CppObject*) = test_icall<decltype(stop_enum)>(
        "UnityEngine.MonoBehaviour::StopCoroutineFromEnumeratorManaged(System.Collections.IEnumerator)");
    void (*stop_name)(Il2CppObject*, Il2CppString*) = test_icall<decltype(stop_name)>(
        "UnityEngine.MonoBehaviour::StopCoroutine(System.String)");
    void (*stop_all)(Il2CppObject*) = test_icall<decltype(stop_all)>("UnityEngine.MonoBehaviour::StopAllCoroutines()");
    void (*release)(intptr_t) = test_icall<decltype(release)>("UnityEngine.Coroutine::ReleaseCoroutine(System.IntPtr)");
    void (*invoke)(Il2CppObject*, Il2CppString*, float, float) = test_icall<decltype(invoke)>(
        "UnityEngine.MonoBehaviour::InvokeDelayed(UnityEngine.MonoBehaviour,System.String,System.Single,System.Single)");
    bool (*pending)(Il2CppObject*, Il2CppString*) = test_icall<decltype(pending)>(
        "UnityEngine.MonoBehaviour::IsInvoking(UnityEngine.MonoBehaviour,System.String)");
    bool (*any)(Il2CppObject*) = test_icall<decltype(any)>(
        "UnityEngine.MonoBehaviour::Internal_IsInvokingAll(UnityEngine.MonoBehaviour)");
    void (*cancel)(Il2CppObject*, Il2CppString*) = test_icall<decltype(cancel)>(
        "UnityEngine.MonoBehaviour::CancelInvoke(UnityEngine.MonoBehaviour,System.String)");
    void (*cancel_all)(Il2CppObject*) = test_icall<decltype(cancel_all)>(
        "UnityEngine.MonoBehaviour::Internal_CancelInvokeAll(UnityEngine.MonoBehaviour)");
};

const DirectCoroutines& direct() {
    static const DirectCoroutines calls;
    return calls;
}

Il2CppString* routine_name() {
    static std::u16string name = u"NamedRoutine";
    return reinterpret_cast<Il2CppString*>(&name);
}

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

// ---- Test observation state ----

struct StepLog {
    int frame;
    double time;
    bool in_fixed;
    std::string tag;
};
std::vector<StepLog> g_log;
std::vector<std::string> g_phase_order_frame1;
std::vector<std::string> g_sched_order;
std::vector<int> g_tied_waiters;

void record(const std::string& tag) {
    g_log.push_back({player::state.frame_count - 1, player::state.time, player::state.in_fixed_update, tag});
}

const StepLog* find_log(const std::string& tag) {
    for (const StepLog& l : g_log)
        if (l.tag == tag) return &l;
    return nullptr;
}

// Owners created in sceneLoaded and driven across frames
GameObject* g_driver_go = nullptr;
GameObject* g_main_go = nullptr;
MonoBehaviour* g_owner_a = nullptr;
MonoBehaviour* g_owner_b = nullptr;  // sibling on g_main_go

GameObject* g_disable_mb_go = nullptr;
MonoBehaviour* g_disable_mb = nullptr;

GameObject* g_deact_go = nullptr;
MonoBehaviour* g_deact_mb = nullptr;

GameObject* g_inactive_go = nullptr;
MonoBehaviour* g_inactive_mb = nullptr;

GameObject* g_destroy_mb_go = nullptr;
MonoBehaviour* g_destroy_mb = nullptr;

GameObject* g_destroy_go = nullptr;
MonoBehaviour* g_destroy_go_mb = nullptr;

GameObject* g_deferred_destroy_go = nullptr;
MonoBehaviour* g_deferred_destroy_mb = nullptr;

GameObject* g_invoke_off_go = nullptr;
MonoBehaviour* g_invoke_off_mb = nullptr;

GameObject* g_invoke_dis_go = nullptr;
MonoBehaviour* g_invoke_dis_mb = nullptr;

// Coroutine handles/enumerators for StopCoroutine tests
Il2CppObject* g_stop_by_ptr_coro = nullptr;
Il2CppObject* g_stop_by_enum_obj = nullptr;
bool g_named_coro_ran_step0 = false;
int g_named_coro_ticks = 0;
int g_unnamed_coro_ticks = 0;
int g_stop_ptr_ticks = 0;
int g_stop_enum_ticks = 0;
int g_stop_all_a_ticks = 0;
int g_stop_all_b_ticks = 0;
int g_disabled_mb_coro_ticks = 0;
int g_deact_go_coro_ticks = 0;
int g_destroyed_mb_coro_ticks = 0;
int g_destroyed_go_coro_ticks = 0;
int g_deferred_go_coro_ticks = 0;
int g_inactive_start_ticks = 0;
int g_message_coro_ticks = 0;
int g_message_coro_ticks_at_send = 0;
bool g_disabled_mb_start_ran_step0 = false;
int g_disabled_mb_start_ticks = 0;

// Invoke counters & timestamps
std::vector<double> g_oneshot_times;
std::vector<double> g_repeater_times;
int g_cancel_specific_a_count = 0;
int g_cancel_specific_b_count = 0;
int g_batch_first_count = 0;
int g_batch_second_count = 0;
int g_invoke_dis_count = 0;
int g_invoke_off_count = 0;
int g_invoke_destroyed_mb_count = 0;
int g_invoke_destroyed_go_count = 0;
bool g_is_invoking_oneshot_before = false;
bool g_is_invoking_other_before = false;
bool g_is_invoking_oneshot_after = true;
bool g_is_invoking_repeater_before_cancel = false;
bool g_is_invoking_repeater_after_cancel = true;
bool g_is_invoking_after_destroy = true;

int g_driver_frame = -1;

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

MonoBehaviour* attach_worker(GameObject* go, bool enabled = true) {
    MonoBehaviour* mb = player::create_script(go, as_il2cpp(&g_worker_script));
    mb->did_awake = true;
    mb->enabled = enabled;
    mb->enabled_active = enabled && go->active_in_hierarchy();
    return mb;
}

void on_scene_loaded(int32_t) {
    g_driver_go = make_go("Driver");
    MonoBehaviour* drv = player::create_script(g_driver_go, as_il2cpp(&g_driver_script));
    drv->enabled = false;
    player::set_behaviour_enabled(drv, true);

    g_main_go = make_go("Main");
    g_owner_a = attach_worker(g_main_go);
    g_owner_b = attach_worker(g_main_go);

    // 1. Synchronous step 0 + yield return null + WaitForSeconds(0.05f)
    player::start_coroutine(g_owner_a, make_enumerator([](FakeEnumerator& e) {
        if (e.step == 0) {
            record("basic:step0");
            e.current = nullptr;  // yield return null -> next frame
            e.step = 1;
            return true;
        }
        if (e.step == 1) {
            record("basic:after_null");
            e.current = make_wait_for_seconds(0.05f);
            e.step = 2;
            return true;
        }
        if (e.step == 2) {
            record("basic:after_wfs");
            return false;
        }
        return false;
    }));
    // Step 0 must already have executed synchronously inside StartCoroutine.
    expect(find_log("basic:step0") != nullptr, "StartCoroutine executes first MoveNext synchronously");

    // 2. Nested IEnumerator + yield return Coroutine (child)
    player::start_coroutine(g_owner_a, make_enumerator([](FakeEnumerator& e) {
        if (e.step == 0) {
            record("nested:outer0");
            e.current = make_enumerator([](FakeEnumerator& inner) {
                if (inner.step == 0) {
                    record("nested:inner0");
                    inner.current = nullptr;  // 1 frame
                    inner.step = 1;
                    return true;
                }
                record("nested:inner1");
                return false;
            });
            e.step = 1;
            return true;
        }
        if (e.step == 1) {
            record("nested:outer_after_inner");
            // Yield a child Coroutine that waits 2 frames.
            Il2CppObject* child = player::start_coroutine(g_owner_a, make_enumerator([](FakeEnumerator& c) {
                if (c.step < 2) {
                    c.current = nullptr;
                    c.step++;
                    return true;
                }
                record("nested:child_done");
                return false;
            }));
            e.current = child;
            e.step = 2;
            return true;
        }
        record("nested:outer_after_child");
        return false;
    }));

    // 2b. DelayedCallManager ordering: yield return null fires before WaitForSeconds on the same frame,
    //     and earlier WaitForSeconds target times fire before later target times even when started second.
    player::start_coroutine(g_owner_b, make_enumerator([](FakeEnumerator& e) {
        if (e.step == 0) {
            e.current = make_wait_for_seconds(0.035f);  // started at t=0.00 -> due 0.035, fires at frame 1 (t=0.04)
            e.step = 1;
            return true;
        }
        g_sched_order.push_back("w35");
        return false;
    }));
    player::start_coroutine(g_owner_b, make_enumerator([](FakeEnumerator& e) {
        if (e.step == 0) {
            e.current = make_wait_for_seconds(0.030f);  // started second, due 0.030 < 0.035, fires first at frame 1
            e.step = 1;
            return true;
        }
        g_sched_order.push_back("w30");
        return false;
    }));
    player::start_coroutine(g_owner_b, make_enumerator([](FakeEnumerator& e) {
        if (e.step < 2) {
            e.current = nullptr;  // resumes frame 0, then frame 1 before WaitForSeconds
            e.step++;
            return true;
        }
        g_sched_order.push_back("null_f1");
        return false;
    }));

    // An earlier waiter cancels a later one and forces growth of both the order vector and
    // the owning map while this tick holds its snapshot. The new waits must not join the pass.
    auto* churn = attach_worker(make_go("Waiters"), true);
    for (int i = 0; i < 3; ++i) {
        player::start_coroutine(churn, make_enumerator([churn, i](FakeEnumerator& e) {
            if (e.step++ == 0) {
                e.current = make_wait_for_seconds(0.035f);
                return true;
            }
            g_tied_waiters.push_back(i);
            if (i == 0) {
                player::stop_coroutine_name(churn, "Cancel");
                for (int j = 0; j < 256; ++j)
                    player::start_coroutine(churn, make_enumerator([](FakeEnumerator& child) {
                        if (child.step++ == 0) {
                            child.current = nullptr;
                            return true;
                        }
                        if (player::state.frame_count != 3) g_tied_waiters.push_back(-1);
                        return false;
                    }));
            }
            return false;
        }), i == 1 ? "Cancel" : "Keep");
    }

    // 3. StopCoroutine tests: by handle, by enumerator, by name, plus StopAllCoroutines sibling isolation.
    const auto& api = direct();
    auto* self = managed::wrapper_of(g_owner_a);
    expect(api.is_script(self) && !api.is_script(nullptr) && !api.is_script(managed::wrapper_of(g_main_go)),
           "IsObjectMonoBehaviour accepts a live script only");
    g_stop_by_ptr_coro = api.start(self, make_enumerator([](FakeEnumerator& e) {
        g_stop_ptr_ticks++;
        e.current = nullptr;
        return true;
    }));
    expect(g_stop_ptr_ticks == 1 && coroutine_handle_ptr(g_stop_by_ptr_coro) != 0,
           "direct start runs immediately and returns a managed Coroutine with m_Ptr");
    g_stop_by_enum_obj = make_enumerator([](FakeEnumerator& e) {
        g_stop_enum_ticks++;
        e.current = nullptr;
        return true;
    });
    expect(!api.start(nullptr, g_stop_by_enum_obj) && !api.start(self, nullptr) && !api.start_name(self, nullptr, nullptr),
           "null owner, enumerator or name cannot start a coroutine");
    auto* by_enum = api.start(self, g_stop_by_enum_obj);
    api.release(coroutine_handle_ptr(by_enum));  // Finalizing a wrapper must not stop the running enumerator.
    api.release(0);
    expect(api.start_name(self, routine_name(), g_stop_by_enum_obj) && g_named_coro_ran_step0,
           "direct named start forwards its argument and runs synchronously");
    api.stop(nullptr, g_stop_by_ptr_coro);
    api.stop(managed::wrapper_of(g_owner_b), g_stop_by_ptr_coro);
    api.stop(self, nullptr);
    api.stop_enum(nullptr, g_stop_by_enum_obj);
    api.stop_enum(self, nullptr);
    api.stop_name(nullptr, routine_name());
    api.stop_name(self, nullptr);
    api.stop_all(nullptr);
    player::start_coroutine(g_owner_a, make_enumerator([](FakeEnumerator& e) {
        g_unnamed_coro_ticks++;
        e.current = nullptr;
        return true;
    }));
    // Sibling MonoBehaviour on the SAME GameObject: StopAllCoroutines(owner_a) must NOT touch owner_b!
    player::start_coroutine(g_owner_b, make_enumerator([](FakeEnumerator& e) {
        g_stop_all_b_ticks++;
        e.current = nullptr;
        return true;
    }));

    // 4. Invoke / InvokeRepeating / CancelInvoke / IsInvoking
    std::u16string once = u"OneShot", repeat = u"Repeater", cancel = u"CancelTargetA", other = u"NonExistent";
    auto name = [](std::u16string& s) { return reinterpret_cast<Il2CppString*>(&s); };
    api.invoke(self, name(once), 0.04f, 0.0f);
    g_is_invoking_oneshot_before = api.pending(self, name(once));
    g_is_invoking_other_before = api.pending(self, name(other));
    api.invoke(self, name(repeat), 0.02f, 0.04f);
    api.invoke(self, name(cancel), 0.04f, 0.0f);
    player::invoke_delayed(g_owner_a, "CancelTargetB", 0.04f, 0.0f);
    api.cancel(self, name(cancel));
    auto* sibling = managed::wrapper_of(g_owner_b);
    api.invoke(sibling, name(once), 0.04f, 0.0f);
    expect(api.any(sibling) && api.pending(sibling, name(once)), "sibling has its own pending invoke");
    api.cancel_all(sibling);
    api.cancel_all(nullptr);
    expect(!api.any(sibling) && !api.any(nullptr) && api.any(self) && api.pending(self, name(once)),
           "direct CancelInvoke preserves other owners on the same GameObject");
    // Same-frame batch cancellation: BatchFirst cancels BatchSecond at t=0.06
    player::invoke_delayed(g_owner_a, "BatchFirst", 0.06f, 0.0f);
    player::invoke_delayed(g_owner_a, "BatchSecond", 0.06f, 0.0f);

    // 5. Teardown owners
    // 5a. Disabled MonoBehaviour on active GameObject: running coroutine keeps running, AND starting one succeeds!
    g_disable_mb_go = make_go("DisabledMB");
    g_disable_mb = attach_worker(g_disable_mb_go, true);
    player::start_coroutine(g_disable_mb, make_enumerator([](FakeEnumerator& e) {
        g_disabled_mb_coro_ticks++;
        e.current = nullptr;
        return true;
    }));
    player::set_behaviour_enabled(g_disable_mb, false);
    // Start a second coroutine AFTER disabling the MonoBehaviour on an active GameObject (Unity allows this).
    player::start_coroutine(g_disable_mb, make_enumerator([](FakeEnumerator& e) {
        if (e.step == 0) g_disabled_mb_start_ran_step0 = true;
        g_disabled_mb_start_ticks++;
        e.step++;
        e.current = nullptr;
        return true;
    }));

    // 5b. Deactivated GameObject (even if reactivated same frame!) stops coroutines immediately.
    g_deact_go = make_go("DeactivatedGO");
    g_deact_mb = attach_worker(g_deact_go, true);
    player::start_coroutine(g_deact_mb, make_enumerator([](FakeEnumerator& e) {
        g_deact_go_coro_ticks++;
        e.current = nullptr;
        return true;
    }));
    auto* sleeper = make_enumerator([](FakeEnumerator& e) {
        e.current = make_wait_for_seconds(1000.f);
        return true;
    });
    player::start_coroutine(g_deact_mb, sleeper);
    expect(std::find(g_gc_handles.begin(), g_gc_handles.end(), sleeper) != g_gc_handles.end(),
           "sleeping enumerator is rooted");
    player::set_active(g_deact_go, false);
    expect(std::find(g_gc_handles.begin(), g_gc_handles.end(), sleeper) == g_gc_handles.end(),
           "deactivation releases a sleeping enumerator immediately");
    player::set_active(g_deact_go, true);  // same-frame reactivation must NOT resurrect the stopped coroutine!

    // 5c. Inactive GameObject: StartCoroutine must fail and never call MoveNext.
    g_inactive_go = make_go("InactiveGO", false);
    g_inactive_mb = attach_worker(g_inactive_go, true);
    Il2CppObject* inactive_res = player::start_coroutine(g_inactive_mb, make_enumerator([](FakeEnumerator&) {
        g_inactive_start_ticks++;
        return false;
    }));
    expect(inactive_res == nullptr && g_inactive_start_ticks == 0,
           "StartCoroutine on inactive GameObject returns null and does not run MoveNext");

    // 5c''. SendMessage to a method returning IEnumerator starts it as a coroutine (Unity's
    // InvokeMethodOrCoroutineChecked): its first step runs inside the call, the rest on the following frames.
    {
        GameObject* go = make_go("MessageCoroutineGO");
        attach_worker(go, true);
        player::send_message(go, "LaunchRoutine", nullptr, 1);
        g_message_coro_ticks_at_send = g_message_coro_ticks;
    }

    // 5c'. A coroutine that ends in its synchronous first step gets no handle (Unity returns null); one that yields
    // does. Games rely on it: `if (c == null) c = StartCoroutine(...)` restarts only once the last run is over.
    {
        auto* owner = managed::wrapper_of(attach_worker(make_go("NullHandleGO"), true));
        int immediate_ticks = 0;
        Il2CppObject* immediate = api.start(owner, make_enumerator([&immediate_ticks](FakeEnumerator&) {
            immediate_ticks++;
            return false;
        }));
        expect(immediate == nullptr && immediate_ticks == 1,
               "StartCoroutine returns null when the coroutine finishes in its first MoveNext");
        Il2CppObject* yielding = api.start(owner, make_enumerator([](FakeEnumerator& e) {
            if (e.step++ > 0) return false;
            e.current = nullptr;
            return true;
        }));
        expect(yielding != nullptr && coroutine_handle_ptr(yielding) != 0,
               "StartCoroutine returns a Coroutine when the first MoveNext yields");
    }

    // 5d. Destroyed MonoBehaviour / Destroyed GameObject / Deferred Destroy(go)
    g_destroy_mb_go = make_go("DestroyMB");
    g_destroy_mb = attach_worker(g_destroy_mb_go, true);
    api.start(managed::wrapper_of(g_destroy_mb), make_enumerator([](FakeEnumerator& e) {
        g_destroyed_mb_coro_ticks++;
        e.current = nullptr;
        return true;
    }));
    player::invoke_delayed(g_destroy_mb, "DestroyedMBInvoke", 0.04f, 0.0f);

    g_destroy_go = make_go("DestroyGO");
    g_destroy_go_mb = attach_worker(g_destroy_go, true);
    player::start_coroutine(g_destroy_go_mb, make_enumerator([](FakeEnumerator& e) {
        g_destroyed_go_coro_ticks++;
        e.current = nullptr;
        return true;
    }));
    player::invoke_delayed(g_destroy_go_mb, "DestroyedGOInvoke", 0.04f, 0.0f);

    g_deferred_destroy_go = make_go("DeferredDestroyGO");
    g_deferred_destroy_mb = attach_worker(g_deferred_destroy_go, true);
    player::start_coroutine(g_deferred_destroy_mb, make_enumerator([](FakeEnumerator& e) {
        g_deferred_go_coro_ticks++;
        e.current = nullptr;
        return true;
    }));

    // 5e. Invoke on disabled MonoBehaviour and inactive GameObject (Unity: both still fire!)
    g_invoke_dis_go = make_go("InvokeDisabledMB");
    g_invoke_dis_mb = attach_worker(g_invoke_dis_go, false);
    player::invoke_delayed(g_invoke_dis_mb, "DisabledMBInvoke", 0.04f, 0.0f);

    g_invoke_off_go = make_go("InvokeInactiveGO", false);
    g_invoke_off_mb = attach_worker(g_invoke_off_go, true);
    player::invoke_delayed(g_invoke_off_mb, "InactiveGOInvoke", 0.04f, 0.0f);

    // 6. Direct bool0/obj0 optimization coverage:
    // 6a. Boxed value-type (struct) enumerator: must decline direct hooks and advance state across frames via fallback.
    player::start_coroutine(g_owner_b, make_enumerator_of(g_struct_enumerator, [](FakeEnumerator& e) {
        g_struct_enum_steps++;
        if (e.step++ < 2) {
            e.current = nullptr;
            return true;
        }
        return false;
    }));

    // 6b. Lazy .cctor enumerator: first step via il2cpp_runtime_invoke (completes .cctor), subsequent steps promoted to direct.
    player::start_coroutine(g_owner_b, make_enumerator_of(g_lazy_cctor_enumerator, [](FakeEnumerator& e) {
        if (e.step++ < 3) {
            e.current = nullptr;
            return true;
        }
        return false;
    }));

    // 6c. CustomYieldInstruction using direct_bool0 for keepWaiting/MoveNext polling.
    player::start_coroutine(g_owner_b, make_enumerator([](FakeEnumerator& e) {
        if (e.step == 0) {
            e.current = make_enumerator_of(g_custom_wait_yield, [](FakeEnumerator& cy) {
                return cy.step++ < 2;  // keepWaiting true twice, false on 3rd poll -> resume
            });
            e.step = 1;
            return true;
        }
        g_custom_yield_resumed = true;
        return false;
    }));

    // 6d. Direct-path exceptions in MoveNext() and get_Current(): logged and contained without stopping siblings.
    player::start_coroutine(g_owner_b, make_enumerator_of(g_throwing_movenext_enumerator, [](FakeEnumerator& e) {
        if (e.step++ == 0) {
            e.current = nullptr;
            return true;
        }
        g_throw_move_after++;
        return false;
    }));
    player::start_coroutine(g_owner_b, make_enumerator_of(g_throwing_current_enumerator, [](FakeEnumerator& e) {
        g_throw_cur_steps++;
        return e.step++ < 1;
    }));

    // 6e. Hoisted icalls::set_phase with phase_generation() restoration across consecutive ready coroutines.
    player::start_coroutine(g_owner_b, make_enumerator([](FakeEnumerator& e) {
        if (e.step++ == 0) {
            e.current = nullptr;
            return true;
        }
        icalls::set_phase("coro-hijack-phase");
        return false;
    }));
    player::start_coroutine(g_owner_b, make_enumerator([](FakeEnumerator& e) {
        if (e.step++ == 0) {
            e.current = nullptr;
            return true;
        }
        g_phase_after_hijack = icalls::current_phase();
        return false;
    }));
    player::start_coroutine(g_owner_b, make_enumerator([](FakeEnumerator& e) {
        if (e.step++ == 0) {
            e.current = nullptr;
            return true;
        }
        g_phase_after_clean = icalls::current_phase();
        return false;
    }));

    // 6f. Re-entrant StartCoroutine + StopCoroutine inside MoveNext() and re-entrant Invoke + CancelInvoke inside Invoke.
    player::start_coroutine(g_owner_b, make_enumerator([](FakeEnumerator& e) {
        if (e.step++ == 0) {
            e.current = nullptr;
            return true;
        }
        Il2CppObject* child = player::start_coroutine(g_owner_b, make_enumerator([](FakeEnumerator& c) {
            g_reentrant_coro_child_ticks++;
            c.current = nullptr;
            return true;
        }));
        player::stop_coroutine_ptr(g_owner_b, coroutine_handle_ptr(child));
        return false;
    }));
    player::invoke_delayed(g_owner_b, "ReentrantInvokeA", 0.04f, 0.0f);
    player::invoke_delayed(g_owner_b, "ReentrantInvokeD", 0.04f, 0.0f);
    player::invoke_delayed(g_owner_b, "ReentrantInvokeC", 0.08f, 0.0f);
}

void on_driver_fixed_update() {
    if ((player::state.frame_count - 1) == 1) g_phase_order_frame1.push_back("FixedUpdate");
}

void on_driver_update() {
    g_driver_frame++;
    if (g_driver_frame == 1) {
        g_phase_order_frame1.push_back("Update");
        // Start WaitForEndOfFrame in frame 1's Update: must resume in frame 1 AFTER LateUpdate!
        player::start_coroutine(g_owner_b, make_enumerator([](FakeEnumerator& e) {
            if (e.step == 0) {
                e.current = make_wait_for_eof();
                e.step = 1;
                return true;
            }
            record("eof:resumed");
            if ((player::state.frame_count - 1) == 1) g_phase_order_frame1.push_back("EndOfFrame");
            return false;
        }));
        // Start WaitForFixedUpdate in frame 1's Update: must resume in frame 2's FixedUpdate pass!
        player::start_coroutine(g_owner_b, make_enumerator([](FakeEnumerator& e) {
            if (e.step == 0) {
                e.current = make_wait_for_fixed();
                e.step = 1;
                return true;
            }
            record("fixed:resumed");
            return false;
        }));

        // Stop after the first resume. Earlier null and cross-owner stops must have left these running.
        auto* self = managed::wrapper_of(g_owner_a);
        direct().stop(self, g_stop_by_ptr_coro);
        direct().stop_enum(self, g_stop_by_enum_obj);
        direct().stop_name(self, routine_name());

        // Destroy g_destroy_mb (component), g_destroy_go (immediate), and g_deferred_destroy_go (deferred).
        auto* retired = managed::wrapper_of(g_destroy_mb);
        player::destroy_immediate(g_destroy_mb);
        expect(!direct().is_script(retired) && !direct().start(retired, g_stop_by_enum_obj),
               "destroyed script wrapper cannot restart a coroutine");
        g_is_invoking_after_destroy = player::is_invoking(g_destroy_mb, "DestroyedMBInvoke");
        player::destroy_immediate(g_destroy_go);
        player::destroy(g_deferred_destroy_go, 0.0f);
    }

    if (g_driver_frame == 3) {
        g_is_invoking_oneshot_after = player::is_invoking(g_owner_a, "OneShot");
    }

    // Frame 4 (t = 0.10): test StopAllCoroutines on owner_a (leaving owner_b running)
    if (g_driver_frame == 4) {
        player::start_coroutine(g_owner_a, make_enumerator([](FakeEnumerator& e) {
            g_stop_all_a_ticks++;
            e.current = nullptr;
            return true;
        }));
        direct().stop_all(managed::wrapper_of(g_owner_a));
    }

    // Frame 5 (t = 0.12): start WaitForSeconds(0.03f) & WaitForFixedUpdate on owner_b, then pause timeScale=0!
    if (g_driver_frame == 5) {
        player::start_coroutine(g_owner_b, make_enumerator([](FakeEnumerator& e) {
            if (e.step == 0) {
                e.current = make_wait_for_seconds(0.03f);  // resume_at = 0.15
                e.step = 1;
                return true;
            }
            record("timescale:wfs_resumed");
            return false;
        }));
        player::start_coroutine(g_owner_b, make_enumerator([](FakeEnumerator& e) {
            if (e.step == 0) {
                e.current = make_wait_for_fixed();
                e.step = 1;
                return true;
            }
            record("timescale:fixed_resumed");
            return false;
        }));
        player::state.time_scale = 0.0f;
    }

    // Frame 6..7: timeScale == 0 (t stays 0.12); frame 8: unpause timeScale = 1
    if (g_driver_frame == 8) {
        player::state.time_scale = 1.0f;
    }

    // Frame 9 (t = 0.14): Repeater (invoked at t = 0.02, every 0.04) has fired three times; cancel it before the next!
    if (g_driver_frame == 9) {
        g_is_invoking_repeater_before_cancel = player::is_invoking(g_owner_a, "Repeater");
        player::cancel_invoke(g_owner_a, "Repeater");
        g_is_invoking_repeater_after_cancel = player::is_invoking(g_owner_a, "Repeater");
    }
}

void on_driver_late_update() {
    if ((player::state.frame_count - 1) == 1) g_phase_order_frame1.push_back("LateUpdate");
}

void install_fake_runtime() {
    register_class(g_sys_object, "System", "Object", "mscorlib.dll", nullptr);
    g_sys_object.instance_size = 16;
    register_class(g_sys_ienumerator, "System.Collections", "IEnumerator", "mscorlib.dll", &g_sys_object);

    register_class(g_ue_object, "UnityEngine", "Object", "UnityEngine.CoreModule.dll", &g_sys_object);
    g_ue_object.fields.push_back({"m_CachedPtr", 0});
    register_class(g_ue_game_object, "UnityEngine", "GameObject", "UnityEngine.CoreModule.dll", &g_ue_object);
    register_class(g_ue_component, "UnityEngine", "Component", "UnityEngine.CoreModule.dll", &g_ue_object);
    register_class(g_ue_transform, "UnityEngine", "Transform", "UnityEngine.CoreModule.dll", &g_ue_component);
    register_class(g_ue_rect_transform, "UnityEngine", "RectTransform", "UnityEngine.CoreModule.dll", &g_ue_transform);
    register_class(g_ue_behaviour, "UnityEngine", "Behaviour", "UnityEngine.CoreModule.dll", &g_ue_component);
    register_class(g_ue_mono_behaviour, "UnityEngine", "MonoBehaviour", "UnityEngine.CoreModule.dll", &g_ue_behaviour);
    register_class(g_ue_scriptable_object, "UnityEngine", "ScriptableObject", "UnityEngine.CoreModule.dll",
                   &g_ue_object);
    register_class(g_ue_camera, "UnityEngine", "Camera", "UnityEngine.CoreModule.dll", &g_ue_behaviour);
    register_class(g_ue_audio_listener, "UnityEngine", "AudioListener", "UnityEngine.CoreModule.dll", &g_ue_behaviour);

    register_class(g_ue_coroutine, "UnityEngine", "Coroutine", "UnityEngine.CoreModule.dll", &g_sys_object);
    g_ue_coroutine.instance_size = sizeof(FakeCoroutineObj);
    g_ue_coroutine.fields.push_back({"m_Ptr", offsetof(FakeCoroutineObj, m_Ptr)});

    register_class(g_ue_wait_for_seconds, "UnityEngine", "WaitForSeconds", "UnityEngine.CoreModule.dll", &g_sys_object);
    g_ue_wait_for_seconds.instance_size = sizeof(FakeWaitForSeconds);
    g_ue_wait_for_seconds.fields.push_back({"m_Seconds", offsetof(FakeWaitForSeconds, m_Seconds)});

    register_class(g_ue_wait_for_fixed, "UnityEngine", "WaitForFixedUpdate", "UnityEngine.CoreModule.dll",
                   &g_sys_object);
    register_class(g_ue_wait_for_eof, "UnityEngine", "WaitForEndOfFrame", "UnityEngine.CoreModule.dll", &g_sys_object);
    register_class(g_ue_custom_yield, "UnityEngine", "CustomYieldInstruction", "UnityEngine.CoreModule.dll",
                   &g_sys_ienumerator);

    auto add_enum_methods = [](FakeClass& cls, uint8_t move_dk, uint8_t cur_dk, bool cctor_done,
                               Il2CppException* move_exc = nullptr, Il2CppException* cur_exc = nullptr) {
        add_method(cls, "MoveNext", [](void* self, void**) -> Il2CppObject* {
            auto* en = static_cast<FakeEnumerator*>(self);
            const bool ok = en && en->move_next ? en->move_next(*en) : false;
            return reinterpret_cast<Il2CppObject*>(ok ? &g_box_true : &g_box_false);
        });
        cls.methods.back().direct_kind = move_dk;
        cls.methods.back().cctor_done = cctor_done;
        cls.methods.back().throw_on_direct = move_exc;

        add_method(cls, "get_Current", [](void* self, void**) -> Il2CppObject* {
            auto* en = static_cast<FakeEnumerator*>(self);
            return en ? en->current : nullptr;
        });
        cls.methods.back().direct_kind = cur_dk;
        cls.methods.back().cctor_done = cctor_done;
        cls.methods.back().throw_on_direct = cur_exc;
    };

    register_class(g_script_enumerator, "Game", "ScriptEnumerator", "Assembly-CSharp.dll", &g_sys_ienumerator);
    add_enum_methods(g_script_enumerator, 2, 3, true);

    register_class(g_struct_enumerator, "Game", "StructEnumerator", "Assembly-CSharp.dll", &g_sys_ienumerator);
    g_struct_enumerator.is_valuetype = true;
    add_enum_methods(g_struct_enumerator, 0, 0, true);

    register_class(g_lazy_cctor_enumerator, "Game", "LazyCctorEnumerator", "Assembly-CSharp.dll", &g_sys_ienumerator);
    add_enum_methods(g_lazy_cctor_enumerator, 2, 3, false);

    register_class(g_throwing_movenext_enumerator, "Game", "ThrowingMoveNextEnumerator", "Assembly-CSharp.dll",
                   &g_sys_ienumerator);
    add_enum_methods(g_throwing_movenext_enumerator, 2, 3, true,
                     reinterpret_cast<Il2CppException*>(&g_fake_coro_exc_move), nullptr);

    register_class(g_throwing_current_enumerator, "Game", "ThrowingCurrentEnumerator", "Assembly-CSharp.dll",
                   &g_sys_ienumerator);
    add_enum_methods(g_throwing_current_enumerator, 2, 3, true, nullptr,
                     reinterpret_cast<Il2CppException*>(&g_fake_coro_exc_cur));

    register_class(g_custom_wait_yield, "Game", "CustomWaitYield", "Assembly-CSharp.dll", &g_ue_custom_yield);
    add_enum_methods(g_custom_wait_yield, 2, 3, true);

    register_class(g_driver_script, "Game", "DriverScript", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
    add_method(g_driver_script, "FixedUpdate", [](void*, void**) -> Il2CppObject* {
        on_driver_fixed_update();
        return nullptr;
    });
    add_method(g_driver_script, "Update", [](void*, void**) -> Il2CppObject* {
        on_driver_update();
        return nullptr;
    });
    add_method(g_driver_script, "LateUpdate", [](void*, void**) -> Il2CppObject* {
        on_driver_late_update();
        return nullptr;
    });

    register_class(g_worker_script, "Game", "WorkerScript", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
    add_method(g_worker_script, "NamedRoutine", [](void*, void** args) -> Il2CppObject* {
        expect(args && args[0] == g_stop_by_enum_obj, "direct named start passes its managed object argument by value");
        return make_enumerator([](FakeEnumerator& e) {
            if (e.step == 0) g_named_coro_ran_step0 = true;
            g_named_coro_ticks++;
            e.step++;
            e.current = nullptr;
            return true;
        });
    });
    static FakeType object_type{IL2CPP_TYPE_CLASS, &g_sys_object, false};
    g_worker_script.methods.back().params.push_back(&object_type);
    add_method(g_worker_script, "LaunchRoutine", [](void*, void**) -> Il2CppObject* {
        return make_enumerator([](FakeEnumerator& e) {
            g_message_coro_ticks++;
            if (e.step++ >= 2) return false;
            e.current = nullptr;
            return true;
        });
    });
    {
        static FakeType ienumerator_type{IL2CPP_TYPE_CLASS, &g_sys_ienumerator, false};
        g_worker_script.methods.back().ret = &ienumerator_type;
    }
    add_method(g_worker_script, "OneShot", [](void*, void**) -> Il2CppObject* {
        g_oneshot_times.push_back(player::state.time);
        return nullptr;
    });
    add_method(g_worker_script, "Repeater", [](void*, void**) -> Il2CppObject* {
        g_repeater_times.push_back(player::state.time);
        return nullptr;
    });
    add_method(g_worker_script, "CancelTargetA", [](void*, void**) -> Il2CppObject* {
        g_cancel_specific_a_count++;
        return nullptr;
    });
    add_method(g_worker_script, "CancelTargetB", [](void*, void**) -> Il2CppObject* {
        g_cancel_specific_b_count++;
        return nullptr;
    });
    add_method(g_worker_script, "BatchFirst", [](void*, void**) -> Il2CppObject* {
        g_batch_first_count++;
        player::cancel_invoke(g_owner_a, "BatchSecond");
        return nullptr;
    });
    add_method(g_worker_script, "BatchSecond", [](void*, void**) -> Il2CppObject* {
        g_batch_second_count++;
        return nullptr;
    });
    add_method(g_worker_script, "DisabledMBInvoke", [](void*, void**) -> Il2CppObject* {
        g_invoke_dis_count++;
        return nullptr;
    });
    add_method(g_worker_script, "InactiveGOInvoke", [](void*, void**) -> Il2CppObject* {
        g_invoke_off_count++;
        return nullptr;
    });
    add_method(g_worker_script, "DestroyedMBInvoke", [](void*, void**) -> Il2CppObject* {
        g_invoke_destroyed_mb_count++;
        return nullptr;
    });
    add_method(g_worker_script, "DestroyedGOInvoke", [](void*, void**) -> Il2CppObject* {
        g_invoke_destroyed_go_count++;
        return nullptr;
    });
    add_method(g_worker_script, "ReentrantInvokeA", [](void*, void**) -> Il2CppObject* {
        g_reentrant_invoke_a++;
        player::invoke_delayed(g_owner_b, "ReentrantInvokeB", 0.02f, 0.0f);
        player::cancel_invoke(g_owner_b, "ReentrantInvokeC");
        return nullptr;
    });
    add_method(g_worker_script, "ReentrantInvokeB", [](void*, void**) -> Il2CppObject* {
        g_reentrant_invoke_b++;
        return nullptr;
    });
    add_method(g_worker_script, "ReentrantInvokeC", [](void*, void**) -> Il2CppObject* {
        g_reentrant_invoke_c++;
        return nullptr;
    });
    add_method(g_worker_script, "ReentrantInvokeD", [](void*, void**) -> Il2CppObject* {
        g_reentrant_invoke_d++;
        return nullptr;
    });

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
    il2cpp::il2cpp_class_is_valuetype = [](const Il2CppClass* k) { return k && as_fake(k)->is_valuetype; };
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
    il2cpp::il2cpp_field_get_value = [](Il2CppObject* obj, FieldInfo* f, void* value) {
        std::memcpy(value, reinterpret_cast<uint8_t*>(obj) + as_field(f)->offset, sizeof(intptr_t));
    };
    il2cpp::il2cpp_string_length = [](Il2CppString* s) { return int32_t(reinterpret_cast<std::u16string*>(s)->size()); };
    il2cpp::il2cpp_string_chars = [](Il2CppString* s) {
        return reinterpret_cast<Il2CppChar*>(reinterpret_cast<std::u16string*>(s)->data());
    };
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
    il2cpp::il2cpp_method_get_return_type = [](const MethodInfo* m) -> const Il2CppType* {
        return m ? reinterpret_cast<const Il2CppType*>(as_method(m)->ret) : nullptr;
    };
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
    il2cpp::il2cpp_format_exception = [](const Il2CppException* ex, char* buf, int sz) {
        if (!buf || sz <= 0) return;
        if (ex == reinterpret_cast<const Il2CppException*>(&g_fake_coro_exc_move))
            std::snprintf(buf, size_t(sz), "System.InvalidOperationException: move_next_direct_boom");
        else if (ex == reinterpret_cast<const Il2CppException*>(&g_fake_coro_exc_cur))
            std::snprintf(buf, size_t(sz), "System.InvalidOperationException: get_current_direct_boom");
        else
            std::snprintf(buf, size_t(sz), "System.Exception: synthetic");
    };
    il2cpp::il2cpp_format_stack_trace = [](const Il2CppException*, char* buf, int sz) {
        if (buf && sz > 0) buf[0] = '\0';
    };
    il2cpp::il2cpp_runtime_invoke = [](const MethodInfo* m, void* obj, void** args,
                                       Il2CppException** exc) -> Il2CppObject* {
        if (exc) *exc = nullptr;
        auto* fm = const_cast<FakeMethod*>(as_method(m));
        if (fm) {
            if (fm->owner == &g_script_enumerator) g_script_enum_fallback_calls++;
            if (fm->owner == &g_lazy_cctor_enumerator) {
                if (std::strcmp(fm->name, "MoveNext") == 0) g_lazy_fallback_move++;
                for (FakeMethod& peer : fm->owner->methods) peer.cctor_done = true;
            }
        }
        return (fm && fm->impl) ? fm->impl(obj, args) : nullptr;
    };
    il2cpp::radical_method_direct_bool0 = [](const MethodInfo* m) -> void* {
        const FakeMethod* fm = as_method(m);
        if (!fm || fm->direct_kind != 2 || !fm->cctor_done) return nullptr;
        return const_cast<FakeMethod*>(fm);
    };
    il2cpp::radical_invoke_direct_bool0 = [](void* fn, Il2CppObject* self, bool* out_result) -> Il2CppException* {
        if (out_result) *out_result = false;
        const auto* fm = static_cast<const FakeMethod*>(fn);
        g_direct_bool0_calls++;
        if (fm->owner == &g_struct_enumerator) g_struct_enum_direct_calls++;
        if (fm->owner == &g_lazy_cctor_enumerator) g_lazy_direct_move++;
        if (fm->owner == &g_custom_wait_yield) g_custom_yield_direct_calls++;
        if (fm->throw_on_direct) return fm->throw_on_direct;
        Il2CppObject* r = fm->impl ? fm->impl(self, nullptr) : nullptr;
        if (out_result) *out_result = (r == reinterpret_cast<Il2CppObject*>(&g_box_true));
        return nullptr;
    };
    il2cpp::radical_method_direct_obj0 = [](const MethodInfo* m) -> void* {
        const FakeMethod* fm = as_method(m);
        if (!fm || fm->direct_kind != 3 || !fm->cctor_done) return nullptr;
        return const_cast<FakeMethod*>(fm);
    };
    il2cpp::radical_invoke_direct_obj0 = [](void* fn, Il2CppObject* self, Il2CppObject** out_result) -> Il2CppException* {
        if (out_result) *out_result = nullptr;
        const auto* fm = static_cast<const FakeMethod*>(fn);
        g_direct_obj0_calls++;
        if (fm->owner == &g_struct_enumerator) g_struct_enum_direct_calls++;
        if (fm->owner == &g_lazy_cctor_enumerator) g_lazy_direct_cur++;
        if (fm->throw_on_direct) return fm->throw_on_direct;
        if (out_result) *out_result = fm->impl ? fm->impl(self, nullptr) : nullptr;
        return nullptr;
    };

    expect(managed::init(), "managed::init succeeds with fake IL2CPP table");
}

}  // namespace

RADICAL_TEST_MAIN() {
    radical::test::set_env("RADICAL_FIXED_DT", "1");
    radical::test::set_env("RADICAL_AUDIO", "null");
    radical::test::set_env("RADICAL_WINDOW", "hidden");

    install_fake_runtime();
    direct();
    if (radical::test::g_failures) return 1;

    radical::test::TempDir tmp("coroutines_test");
    const std::vector<uint8_t> empty_sf = build_empty_v22_serialized_file();
    expect(write_bytes((tmp.path() / "globalgamemanagers").string(), empty_sf), "wrote synthetic globalgamemanagers");
    expect(write_bytes((tmp.path() / "level0").string(), empty_sf), "wrote synthetic level0");
    expect(assets::open(tmp.string(), ""), "assets::open opens synthetic empty scene");

    player::set_scene_loaded_observer_for_test(on_scene_loaded);
    player::Options opts;
    opts.frames = 14;  // frames 0..13 (with 3 paused frames 5..7, final scaled time = 0.22s)
    opts.data_dir = tmp.string();
    opts.work_dir = tmp.string();
    opts.sandbox_dir = tmp.string();
    opts.report_path = (tmp.path() / "icall-report.txt").string();
    const int rc = player::run(opts);
    player::set_scene_loaded_observer_for_test(nullptr);
    expect_eq(rc, 0, "player::run completed 14 deterministic frames");

    expect_eq(g_message_coro_ticks_at_send, 1, "SendMessage runs a coroutine receiver's first step inside the call");
    expect_eq(g_message_coro_ticks, 3, "and its later steps as a coroutine on the next frames");

    // 1. yield return null & WaitForSeconds
    {
        const StepLog* after_null = find_log("basic:after_null");
        const StepLog* after_wfs = find_log("basic:after_wfs");
        expect(after_null != nullptr, "yield return null resumed");
        if (after_null) {
            expect_near(after_null->time, 0.02, 1e-6, "yield return null started before frame 0 resumes on frame 0 (t=0.02)");
            expect(!after_null->in_fixed, "yield return null resumes outside FixedUpdate");
        }
        expect(after_wfs != nullptr, "WaitForSeconds(0.05f) resumed");
        if (after_wfs) {
            // Started in Start on frame 0, where time is already one step (0.02), as in Unity.
            expect(after_wfs->time >= 0.07 - 1e-6 && after_wfs->time <= 0.08 + 1e-6,
                   "WaitForSeconds(0.05f) resumes at first frame with time >= 0.07 (t=0.08)");
        }
    }

    // 2. WaitForEndOfFrame and WaitForFixedUpdate phase ordering
    {
        const std::vector<std::string> want_f1 = {"FixedUpdate", "Update", "LateUpdate", "EndOfFrame"};
        expect(g_phase_order_frame1 == want_f1,
               "frame 1 phase order: FixedUpdate -> Update -> LateUpdate -> WaitForEndOfFrame");
        const StepLog* eof = find_log("eof:resumed");
        expect(eof != nullptr && !eof->in_fixed, "WaitForEndOfFrame resumed outside FixedUpdate");
        if (eof) expect_near(eof->time, 0.04, 1e-6, "WaitForEndOfFrame resumed on the same frame (frame 1, t=0.04)");

        const StepLog* fx = find_log("fixed:resumed");
        expect(fx != nullptr, "WaitForFixedUpdate resumed");
        if (fx) {
            expect(fx->in_fixed, "WaitForFixedUpdate resumed inside FixedUpdate pass");
            expect_near(fx->time, 0.06, 1e-6, "WaitForFixedUpdate yielded in frame 1 Update resumes in frame 2 FixedUpdate");
        }
    }

    // 3. timeScale == 0 pauses both WaitForSeconds and WaitForFixedUpdate
    {
        // Started at frame 5 (t = 0.12), timeScale = 0 for frames 5..7 (t stays 0.12), unpaused at frame 8:
        // Frame 9 -> t = 0.14 (FixedUpdate resumes here at t=0.14), Frame 10 -> t = 0.16 (WaitForSeconds(0.03) -> 0.15 resumes here).
        const StepLog* ts_fixed = find_log("timescale:fixed_resumed");
        const StepLog* ts_wfs = find_log("timescale:wfs_resumed");
        expect(ts_fixed != nullptr, "WaitForFixedUpdate resumed after timeScale restored");
        if (ts_fixed) {
            expect(ts_fixed->in_fixed, "paused WaitForFixedUpdate resumed inside FixedUpdate");
            expect(ts_fixed->time >= 0.12 - 1e-6 && ts_fixed->frame >= 9,
                   "WaitForFixedUpdate stayed paused while timeScale == 0");
        }
        expect(ts_wfs != nullptr, "WaitForSeconds resumed after timeScale restored");
        if (ts_wfs) {
            expect(ts_wfs->time >= 0.15 - 1e-6 && ts_wfs->time <= 0.16 + 1e-6,
                   "WaitForSeconds(0.03f) stayed paused at timeScale==0 and resumed at t >= 0.15 (t=0.16)");
        }
    }

    // 4. Nested IEnumerator and yield return Coroutine (child)
    {
        expect(find_log("nested:outer0") != nullptr && find_log("nested:inner0") != nullptr &&
                   find_log("nested:inner1") != nullptr && find_log("nested:outer_after_inner") != nullptr &&
                   find_log("nested:child_done") != nullptr && find_log("nested:outer_after_child") != nullptr,
               "nested IEnumerator and yield return Coroutine both ran to completion");
        const StepLog* child_done = find_log("nested:child_done");
        const StepLog* outer_after = find_log("nested:outer_after_child");
        if (child_done && outer_after) {
            expect(outer_after->frame == child_done->frame,
                   "outer coroutine resumed on the same frame as child coroutine completed");
            expect(outer_after->time >= child_done->time - 1e-6,
                   "outer coroutine resumed only after child coroutine completed");
        }
        expect(g_tied_waiters == std::vector<int>{0, 2},
               "equal deadlines retain yield order across cancellation and reentrant scheduler growth");
        const std::vector<std::string> want_sched = {"null_f1", "w30", "w35"};
        expect(g_sched_order == want_sched,
               "coroutine scheduling order: yield return null before WaitForSeconds, then ascending due_time");
    }

    // 5. StopCoroutine (handle, enumerator, name, cross-owner isolation) & StopAllCoroutines (sibling isolation)
    {
        // Started before frame 0 (step 0 -> tick 1), ticked at frame 0 (tick 2), stopped in frame 1 Update -> must stay at 2!
        expect_eq(g_stop_ptr_ticks, 2, "StopCoroutine(Coroutine) stops the coroutine (and wrong owner does not)");
        expect_eq(g_stop_enum_ticks, 2, "StopCoroutine(IEnumerator) stops the coroutine");
        expect(g_named_coro_ran_step0 && g_named_coro_ticks == 2,
               "StartCoroutine(string) + StopCoroutine(string) stops the named coroutine");
        // Unnamed coroutine on owner_a kept running past frame 1's StopCoroutine(string), then stopped by StopAllCoroutines at frame 4!
        // Ticks: sync (1) + frames 0,1,2,3 (4) = 5; stopped in frame 4 Update before frame 4's coro pass.
        expect_eq(g_unnamed_coro_ticks, 5,
                  "StopCoroutine(string) leaves unnamed coroutines running until StopAllCoroutines");
        expect_eq(g_stop_all_a_ticks, 1, "StopAllCoroutines stops newly started coroutine on owner_a after sync step");
        // Sibling owner_b on the SAME GameObject ran all 14 frames + sync step = 15 ticks.
        expect_eq(g_stop_all_b_ticks, 15,
                  "StopAllCoroutines on one MonoBehaviour does not stop sibling MonoBehaviour's coroutines");
    }

    // 6. Invoke / InvokeRepeating / CancelInvoke / IsInvoking
    {
        expect(g_is_invoking_oneshot_before, "IsInvoking(owner, 'OneShot') true while pending");
        expect(!g_is_invoking_other_before, "IsInvoking(owner, 'NonExistent') false");
        expect(!g_is_invoking_oneshot_after, "IsInvoking(owner, 'OneShot') false after firing");
        expect_eq(g_oneshot_times.size(), size_t(1), "OneShot Invoke fired exactly once");
        if (!g_oneshot_times.empty())
            expect_near(g_oneshot_times[0], 0.04, 1e-6, "OneShot Invoke(0.04f) fired at t=0.04");

        expect(g_is_invoking_repeater_before_cancel, "IsInvoking(owner, 'Repeater') true before CancelInvoke");
        expect(!g_is_invoking_repeater_after_cancel, "IsInvoking(owner, 'Repeater') false after CancelInvoke");
        expect_eq(g_repeater_times.size(), size_t(3), "InvokeRepeating fired 3 times before CancelInvoke");
        if (g_repeater_times.size() == 3) {
            expect_near(g_repeater_times[0], 0.02, 1e-6, "InvokeRepeating 1st fire at t=0.02");
            expect_near(g_repeater_times[1], 0.06, 1e-6, "InvokeRepeating 2nd fire at t=0.06");
            expect_near(g_repeater_times[2], 0.10, 1e-6, "InvokeRepeating 3rd fire at t=0.10");
        }

        expect_eq(g_cancel_specific_a_count, 0, "CancelInvoke(owner, 'CancelTargetA') suppressed A");
        expect_eq(g_cancel_specific_b_count, 1, "CancelInvoke(owner, 'CancelTargetA') left B running");
        expect_eq(g_batch_first_count, 1, "BatchFirst ran");
        expect_eq(g_batch_second_count, 0, "CancelInvoke inside same-frame Invoke batch prevented BatchSecond");

        // Unity contract: Invoke fires on disabled MonoBehaviour and inactive GameObject.
        expect_eq(g_invoke_dis_count, 1, "Invoke still fires when MonoBehaviour.enabled == false");
        expect_eq(g_invoke_off_count, 1, "Invoke still fires when GameObject.activeSelf == false");
    }

    // 7. Teardown of disabled, deactivated, and destroyed owners
    {
        // Disabled MonoBehaviour on active GameObject keeps running coroutines AND allows StartCoroutine!
        expect_eq(g_disabled_mb_coro_ticks, 15,
                  "disabling a MonoBehaviour (enabled=false) does NOT stop running coroutines");
        expect(g_disabled_mb_start_ran_step0 && g_disabled_mb_start_ticks == 15,
               "StartCoroutine on disabled MonoBehaviour (active GameObject) runs normally");

        // Deactivating GameObject stops coroutines immediately, even if reactivated same frame!
        expect_eq(g_deact_go_coro_ticks, 1,
                  "SetActive(false) stops coroutines immediately even when SetActive(true) follows same frame");

        // DestroyImmediate(mb) stops both coroutines and invokes immediately.
        expect_eq(g_destroyed_mb_coro_ticks, 2, "DestroyImmediate(MonoBehaviour) stops its coroutines");
        expect(!g_is_invoking_after_destroy && g_invoke_destroyed_mb_count == 0,
               "DestroyImmediate(MonoBehaviour) cancels its pending Invokes");

        // DestroyImmediate(go) stops coroutines and invokes on attached scripts.
        expect_eq(g_destroyed_go_coro_ticks, 2, "DestroyImmediate(GameObject) stops its scripts' coroutines");
        expect_eq(g_invoke_destroyed_go_count, 0, "DestroyImmediate(GameObject) cancels its scripts' pending Invokes");

        // Deferred Destroy(go): coroutine ticks at frame 1 (before end-of-frame destroy), then stops for frames 2..13!
        expect_eq(g_deferred_go_coro_ticks, 3,
                  "deferred Object.Destroy(GameObject) runs through current frame then stops coroutines");
    }

    // 8. Direct bool0/obj0 coroutine dispatch, boxed struct fallback, lazy .cctor promotion, CustomYieldInstruction,
    //    direct-path exception handling, phase hoisting/restoration, and re-entrant coroutine/invoke mutations.
    {
        expect(g_direct_bool0_calls > 50 && g_direct_obj0_calls > 50,
               "direct bool0/obj0 hooks executed coroutine MoveNext and get_Current");
        expect_eq(g_script_enum_fallback_calls, 0,
                  "class enumerators bypassed il2cpp_runtime_invoke completely");

        expect_eq(g_struct_enum_steps, 3, "boxed struct enumerator ran all 3 steps via fallback");
        expect_eq(g_struct_enum_direct_calls, 0, "boxed struct enumerator never called direct hooks");

        expect_eq(g_lazy_fallback_move, 1, "lazy .cctor enumerator ran step 0 through il2cpp_runtime_invoke");
        expect_eq(g_lazy_direct_move, 3, "lazy .cctor enumerator promoted to direct bool0 for steps 1..3");
        expect_eq(g_lazy_direct_cur, 3, "lazy .cctor enumerator promoted to direct obj0 for get_Current");

        expect(g_custom_yield_resumed && g_custom_yield_direct_calls == 3,
               "CustomYieldInstruction polled via direct_bool0 and resumed after keepWaiting became false");

        expect_eq(g_throw_move_after, 0, "direct MoveNext exception terminated coroutine immediately");
        expect_eq(g_throw_cur_steps, 2, "direct get_Current exception treated as yield return null and continued");
        bool saw_move_exc = false, saw_cur_exc = false;
        for (const auto& rec : managed::exceptions()) {
            if (rec.text.find("move_next_direct_boom") != std::string::npos) saw_move_exc = true;
            if (rec.text.find("get_current_direct_boom") != std::string::npos) saw_cur_exc = true;
        }
        expect(saw_move_exc && saw_cur_exc,
               "exceptions thrown inside direct MoveNext and get_Current were recorded in managed::exceptions()");

        expect_eq(g_phase_after_hijack, std::string("frame 0 Coroutine"),
                  "hoisted set_phase restored phase after previous coroutine mutated phase_generation()");
        expect_eq(g_phase_after_clean, std::string("frame 0 Coroutine"),
                  "hoisted set_phase preserved phase for subsequent coroutines without mutating phase");

        expect_eq(g_reentrant_coro_child_ticks, 1,
                  "re-entrant StartCoroutine + StopCoroutine inside MoveNext ran sync step then stopped");
        expect_eq(g_reentrant_invoke_a, 1, "re-entrant Invoke A fired");
        expect_eq(g_reentrant_invoke_b, 1, "re-entrant Invoke B scheduled from A fired");
        expect_eq(g_reentrant_invoke_c, 0, "re-entrant Invoke C cancelled from A did not fire");
        expect_eq(g_reentrant_invoke_d, 1, "same-frame Invoke D in reused ready batch fired");
    }

    return radical::test::summary("coroutines");
}

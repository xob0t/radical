// Contract tests of the engine's by-value dispatch against by-ref overloads (managed::takes_byref), headless. A fake
// IL2CPP runtime gives the test's scripts managed classes whose methods carry parameter types and by-ref flags, and
// records what reaches il2cpp_runtime_invoke. A by-ref parameter's invoker takes a pointer to a slot; handed a value
// (a string, an object) it would write through it, so Unity never picks such an overload for these and neither may
// the engine:
// - physics messages (player::has_physics_message / send_physics_message, through find_message, which
//   OnRenderImage's lookup shares): OnTriggerEnter2D(ref Collider2D) alone is no receiver; next to a by-value
//   OnTriggerEnter2D(Collider2D), the by-value one is called;
// - StartCoroutine(string, object): Run(ref int) alone isn't started; Run(int) is, with the unboxed value (and,
//   with no value for its int, isn't: radical#477);
// - animation events: OnHit(ref string) gets no call; OnHit(string) gets the event's string;
// - a yielded AsyncOperation is done when the native operation its m_Ptr names is, with no managed call (Unity 6's
//   isDone is an icall, which AOT builds don't invoke by reflection); without m_Ptr, its managed get_isDone is asked;
// - start-up skips only ClassLibraryInitializer.Init, and only when the build can't invoke it (player::skip_engine_init).
#include <cfloat>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "animation/animation.h"
#include "animation/data.h"
#include "animation/objects.h"
#include "core/object.h"
#include "player/player.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"
#include "test_runner.h"

namespace {

using namespace radical;

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

// ---- the fake runtime ----

struct FakeClass;
struct FakeType {
    int type_enum;
    bool byref;
};
struct FakeMethod {
    const char* name;
    std::vector<const FakeType*> params;
    FakeClass* owner = nullptr;
};
struct FakeField {
    const char* name;
    size_t offset;
};
struct FakeClass {
    const char* name;
    std::vector<FakeMethod> methods;
    std::vector<FakeField> fields;
};

const FakeType kString{IL2CPP_TYPE_STRING, false}, kStringRef{IL2CPP_TYPE_STRING, true};
const FakeType kObject{IL2CPP_TYPE_CLASS, false}, kObjectRef{IL2CPP_TYPE_CLASS, true};
const FakeType kInt{IL2CPP_TYPE_I4, false}, kIntRef{IL2CPP_TYPE_I4, true};

// Physics receivers: by-ref only; by-ref listed before by-value.
FakeClass g_trigger_ref{"TriggerRef", {{"OnTriggerEnter2D", {&kObjectRef}}}, {}};
FakeClass g_trigger_both{"TriggerBoth", {{"OnTriggerEnter2D", {&kObjectRef}}, {"OnTriggerEnter2D", {&kObject}}}, {}};
// Coroutines started by name.
FakeClass g_run_ref{"RunRef", {{"Run", {&kIntRef}}}, {}};
FakeClass g_run_val{"RunVal", {{"Run", {&kInt}}}, {}};
// Animation-event receivers.
FakeClass g_hit_ref{"HitRef", {{"OnHit", {&kStringRef}}}, {}};
FakeClass g_hit_val{"HitVal", {{"OnHit", {&kString}}}, {}};
// System.Int32, the one value type: a parameter of kInt's class. A box holds the value past the (fake) header.
FakeClass g_int32{"Int32", {}, {}};
constexpr size_t kBoxHeader = 16;
// AsyncOperation: m_Ptr past the (fake) header, and a managed get_isDone.
FakeClass g_async{"AsyncOperation", {{"get_isDone", {}}}, {{"m_Ptr", 16}}};

FakeClass* fake(Il2CppClass* k) { return reinterpret_cast<FakeClass*>(k); }
Il2CppClass* real(FakeClass* k) { return reinterpret_cast<Il2CppClass*>(k); }
const FakeMethod* fm(const MethodInfo* m) { return reinterpret_cast<const FakeMethod*>(m); }

// Fake objects: zeroed blocks, the engine's m_CachedPtr at offset 0, the class kept on the side.
std::unordered_map<const void*, FakeClass*> g_object_class;
std::unordered_map<const void*, std::string> g_strings;

struct Invoked {
    const FakeMethod* method;
    const void* self;
    std::string string_arg;
    int int_arg = 0;  // an int parameter's value (args[0] points to it)
};
std::vector<Invoked> g_invoked;

void install_fake_runtime() {
    for (FakeClass* k : {&g_trigger_ref, &g_trigger_both, &g_run_ref, &g_run_val, &g_hit_ref, &g_hit_val, &g_async})
        for (FakeMethod& m : k->methods) m.owner = k;
    il2cpp::il2cpp_class_get_name = [](Il2CppClass* k) -> const char* { return fake(k)->name; };
    il2cpp::il2cpp_class_get_namespace = [](Il2CppClass*) -> const char* { return "Game"; };
    il2cpp::il2cpp_class_get_declaring_type = [](Il2CppClass*) -> Il2CppClass* { return nullptr; };
    il2cpp::il2cpp_class_get_parent = [](Il2CppClass*) -> Il2CppClass* { return nullptr; };
    il2cpp::il2cpp_class_get_methods = [](Il2CppClass* k, void** iter) -> const MethodInfo* {
        const uintptr_t i = reinterpret_cast<uintptr_t>(*iter);
        if (i >= fake(k)->methods.size()) return nullptr;
        *iter = reinterpret_cast<void*>(i + 1);
        return reinterpret_cast<const MethodInfo*>(&fake(k)->methods[i]);
    };
    il2cpp::il2cpp_class_get_method_from_name = [](Il2CppClass* k, const char* name, int argc) -> const MethodInfo* {
        for (FakeMethod& m : fake(k)->methods)
            if (std::strcmp(m.name, name) == 0 && (argc < 0 || int(m.params.size()) == argc))
                return reinterpret_cast<const MethodInfo*>(&m);
        return nullptr;
    };
    il2cpp::il2cpp_class_get_field_from_name = [](Il2CppClass* k, const char* name) -> FieldInfo* {
        for (FakeField& f : fake(k)->fields)
            if (std::strcmp(f.name, name) == 0) return reinterpret_cast<FieldInfo*>(&f);
        return nullptr;
    };
    il2cpp::il2cpp_field_get_offset = [](FieldInfo* f) { return reinterpret_cast<FakeField*>(f)->offset; };
    il2cpp::il2cpp_field_get_value = [](Il2CppObject* obj, FieldInfo* f, void* out) {
        std::memcpy(out, reinterpret_cast<char*>(obj) + reinterpret_cast<FakeField*>(f)->offset, sizeof(intptr_t));
    };
    il2cpp::il2cpp_method_get_param_count = [](const MethodInfo* m) -> uint32_t { return uint32_t(fm(m)->params.size()); };
    il2cpp::il2cpp_method_get_param = [](const MethodInfo* m, uint32_t i) -> const Il2CppType* {
        return reinterpret_cast<const Il2CppType*>(fm(m)->params[i]);
    };
    il2cpp::il2cpp_method_is_instance = [](const MethodInfo*) -> bool { return true; };
    il2cpp::il2cpp_method_get_name = [](const MethodInfo* m) -> const char* { return fm(m)->name; };
    il2cpp::il2cpp_method_get_class = [](const MethodInfo* m) -> Il2CppClass* { return real(fm(m)->owner); };
    il2cpp::il2cpp_type_get_type = [](const Il2CppType* t) -> int { return reinterpret_cast<const FakeType*>(t)->type_enum; };
    il2cpp::il2cpp_type_is_byref = [](const Il2CppType* t) -> bool { return reinterpret_cast<const FakeType*>(t)->byref; };
    il2cpp::il2cpp_class_from_type = [](const Il2CppType* t) -> Il2CppClass* {
        return reinterpret_cast<const FakeType*>(t)->type_enum == IL2CPP_TYPE_I4 ? real(&g_int32) : real(&g_hit_val);
    };
    il2cpp::il2cpp_class_is_valuetype = [](const Il2CppClass* k) -> bool { return k == real(&g_int32); };
    il2cpp::il2cpp_object_unbox = [](Il2CppObject* o) -> void* { return reinterpret_cast<char*>(o) + kBoxHeader; };
    il2cpp::il2cpp_class_is_enum = [](const Il2CppClass*) -> bool { return false; };
    il2cpp::il2cpp_object_new = [](const Il2CppClass* k) -> Il2CppObject* {
        void* o = std::calloc(1, 64);
        g_object_class[o] = reinterpret_cast<FakeClass*>(const_cast<Il2CppClass*>(k));
        return static_cast<Il2CppObject*>(o);
    };
    il2cpp::il2cpp_object_get_class = [](Il2CppObject* o) -> Il2CppClass* {
        auto it = g_object_class.find(o);
        return it == g_object_class.end() ? nullptr : real(it->second);
    };
    il2cpp::il2cpp_string_new = [](const char* s) -> Il2CppString* {
        void* o = std::calloc(1, 32);
        g_strings[o] = s ? s : "";
        return static_cast<Il2CppString*>(o);
    };
    il2cpp::il2cpp_gc_alloc_fixed = [](size_t size) -> void* { return std::calloc(1, size); };
    il2cpp::il2cpp_gc_wbarrier_set_field = [](Il2CppObject*, void** target, void* value) { *target = value; };
    il2cpp::il2cpp_runtime_invoke = [](const MethodInfo* m, void* obj, void** args, Il2CppException** exc) -> Il2CppObject* {
        if (exc) *exc = nullptr;
        Invoked inv{fm(m), obj, {}};
        if (args && !fm(m)->params.empty() && fm(m)->params[0]->type_enum == IL2CPP_TYPE_STRING) {
            auto it = g_strings.find(args[0]);
            if (it != g_strings.end()) inv.string_arg = it->second;
        }
        if (args && !fm(m)->params.empty() && fm(m)->params[0]->type_enum == IL2CPP_TYPE_I4 && !fm(m)->params[0]->byref)
            std::memcpy(&inv.int_arg, args[0], sizeof(int));
        g_invoked.push_back(inv);
        return nullptr;
    };
}

// A boxed int, as StartCoroutine(string, object) gets it.
Il2CppObject* box_int(int v) {
    Il2CppObject* o = il2cpp::il2cpp_object_new(real(&g_int32));
    std::memcpy(reinterpret_cast<char*>(o) + kBoxHeader, &v, sizeof v);
    return o;
}

int calls_of(const char* method) {
    int n = 0;
    for (const Invoked& i : g_invoked) n += std::strcmp(i.method->name, method) == 0;
    return n;
}

// A GameObject with an awakened script of `klass`, its wrapper made and bound.
MonoBehaviour* script(FakeClass* klass, GameObject** out_go = nullptr) {
    auto* go = new GameObject();
    go->add_component(new Transform());
    auto* mb = new MonoBehaviour();
    mb->did_awake = true;
    mb->managed_class.store(real(klass));
    go->add_component(mb);
    managed::wrapper_of(mb);
    if (out_go) *out_go = go;
    return mb;
}

// ---- an Animator whose only state loops a clip with one event (animator_test.cpp's shapes) ----

uint32_t h(const char* s) { return anim::crc32(std::string(s)); }

Animator* event_animator(GameObject* go) {
    auto d = std::make_shared<anim::ClipData>();
    anim::Event e;
    e.time = 0.05f;
    e.function = "OnHit";
    e.string_param = "boom";
    e.message_options = 1;  // DontRequireReceiver
    d->events.push_back(e);
    d->start = 0;
    d->stop = 1.0f;
    d->loop_time = true;
    auto* clip = new AnimationClip();
    clip->name = "Hit";
    clip->length = 1.0f;
    clip->loop_time = true;
    clip->data = d;
    auto* ctrl = new RuntimeAnimatorController(ClassID::AnimatorController);
    ctrl->clips = {clip};
    auto cd = std::make_shared<anim::ControllerData>();
    cd->layers.push_back(anim::Layer{});
    anim::StateMachine sm;
    anim::State s;
    s.name_hash = h("Hit");
    s.full_path_hash = h("Base Layer.Hit");
    s.blend_tree_index = {0};
    anim::BlendTree t;
    anim::BlendNode leaf;
    leaf.clip_index = 0;
    t.nodes.push_back(leaf);
    s.blend_trees.push_back(t);
    sm.states.push_back(s);
    cd->state_machines.push_back(sm);
    ctrl->data = cd;
    auto* a = new Animator();
    go->add_component(a);
    a->controller = ctrl;
    a->ensure_initialized();
    return a;
}

}  // namespace

RADICAL_TEST_MAIN() {
    install_fake_runtime();

    // 1. Physics messages (find_message: also OnRenderImage's lookup).
    {
        GameObject* go_ref = nullptr;
        GameObject* go_both = nullptr;
        script(&g_trigger_ref, &go_ref);
        script(&g_trigger_both, &go_both);
        expect(!player::has_physics_message(go_ref, "OnTriggerEnter2D"),
               "OnTriggerEnter2D(ref Collider2D) alone is no physics-message receiver");
        g_invoked.clear();
        player::send_physics_message(go_ref, "OnTriggerEnter2D", nullptr);
        expect(g_invoked.empty(), "and gets no call");
        expect(player::has_physics_message(go_both, "OnTriggerEnter2D"), "next to a by-value overload, there is one");
        g_invoked.clear();
        player::send_physics_message(go_both, "OnTriggerEnter2D", nullptr);
        expect(g_invoked.size() == 1 && g_invoked[0].method == &g_trigger_both.methods[1],
               "and the by-value OnTriggerEnter2D(Collider2D) is the one called");
    }

    // 2. StartCoroutine(string, object).
    {
        MonoBehaviour* ref = script(&g_run_ref);
        MonoBehaviour* val = script(&g_run_val);
        g_invoked.clear();
        player::start_coroutine_by_name(ref, "Run", box_int(3));
        player::start_coroutine_by_name(ref, "Run", nullptr);
        expect(g_invoked.empty(), "StartCoroutine(\"Run\", 3) doesn't start Run(ref int), nor without a value");
        player::start_coroutine_by_name(val, "Run", box_int(3));
        expect(g_invoked.size() == 1 && g_invoked[0].method == &g_run_val.methods[0] && g_invoked[0].int_arg == 3,
               "it starts Run(int), with the unboxed 3");
        g_invoked.clear();
        player::start_coroutine_by_name(val, "Run", nullptr);
        expect(g_invoked.empty(), "with no value for Run(int)'s int it isn't started (radical#477)");
    }

    // 3. Animation events.
    {
        GameObject* go_ref = nullptr;
        GameObject* go_val = nullptr;
        script(&g_hit_ref, &go_ref);
        script(&g_hit_val, &go_val);
        event_animator(go_ref);
        event_animator(go_val);
        g_invoked.clear();
        for (int i = 0; i < 3; i++) anim::update(0.1f, 0.1f, 1.0f);
        int ref_calls = 0, val_calls = 0;
        bool string_ok = true;
        for (const Invoked& inv : g_invoked) {
            if (inv.method == &g_hit_ref.methods[0]) ref_calls++;
            if (inv.method == &g_hit_val.methods[0]) {
                val_calls++;
                string_ok = string_ok && inv.string_arg == "boom";
            }
        }
        expect(ref_calls == 0, "an AnimationEvent doesn't call OnHit(ref string)");
        expect(val_calls == 1 && string_ok, "it calls OnHit(string) once, with the event's string");
    }

    // 4. A yielded AsyncOperation.
    {
        const intptr_t op = player::create_completed_async_op();
        Il2CppObject* with_ptr = il2cpp::il2cpp_object_new(real(&g_async));
        std::memcpy(reinterpret_cast<char*>(with_ptr) + 16, &op, sizeof op);
        g_invoked.clear();
        expect(player::async_op_wrapper_is_done(with_ptr) && g_invoked.empty(),
               "an AsyncOperation with a native operation: done from it, no managed call");
        Il2CppObject* without = il2cpp::il2cpp_object_new(real(&g_async));
        player::async_op_wrapper_is_done(without);
        expect(calls_of("get_isDone") == 1, "without one, its managed get_isDone is asked");
        player::async_op_destroy(op);
    }

    // 5. Start-up's engine init: only ClassLibraryInitializer.Init may be skipped, when it can't be invoked.
    {
        static bool invokable = false;
        il2cpp::radical_method_invokable_fn saved = il2cpp::radical_method_invokable;
        il2cpp::radical_method_invokable = [](const MethodInfo*) -> bool { return invokable; };
        const MethodInfo* m = reinterpret_cast<const MethodInfo*>(&g_async.methods[0]);
        expect(player::skip_engine_init("ClassLibraryInitializer", m),
               "ClassLibraryInitializer.Init is skipped when the build can't invoke it");
        expect(!player::skip_engine_init("UnitySynchronizationContext", m),
               "InitializeSynchronizationContext is never skipped: it fails as usual");
        invokable = true;
        expect(!player::skip_engine_init("ClassLibraryInitializer", m), "an invokable ClassLibraryInitializer.Init runs");
        il2cpp::radical_method_invokable = nullptr;
        expect(!player::skip_engine_init("ClassLibraryInitializer", m), "without the hook (libil2cpp) it runs");
        il2cpp::radical_method_invokable = saved;
    }

    std::printf("%s (%d failures)\n", g_failures ? "FAILED" : "ok", g_failures);
    return g_failures ? 1 : 0;
}

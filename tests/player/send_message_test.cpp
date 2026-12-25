// GameObject.SendMessage and MonoBehaviour.OnCancellationTokenCreated (bindings/core.cpp, player::send_message), the
// parts that need no managed runtime: SendMessage reaches no inactive GameObject and reports a missing receiver once
// per name; OnCancellationTokenCreated marks the script so its destroy cancels the token (MonoBehaviour.RaiseCancellation,
// which tests/dn2cpp/native_invokers_test.py checks a dn2cpp build can call). Headless.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "core/log.h"
#include "core/object.h"
#include "core/profile.h"
#include "player/player.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"

using namespace radical;

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

int count_lines(const std::string& text, const std::string& needle) {
    int n = 0;
    for (size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1)) n++;
    return n;
}

}  // namespace

int main() {
    profile::set_main_thread();  // the late-token raise runs on the main thread only
    log_open("send_message_test.log");
    auto* go = new GameObject();
    go->name = "Target";
    go->add_component(new Transform());

    expect(!player::send_message(go, "OnHit", nullptr, 0), "a GameObject with no scripts receives nothing");
    expect(!player::send_message(go, "OnHit", nullptr, 0), "twice");
    expect(!player::send_message(go, "OnQuiet", nullptr, 1), "DontRequireReceiver: nothing received, nothing logged");
    go->set_active_self(false);
    expect(!player::send_message(go, "OnHit", nullptr, 1), "an inactive GameObject receives nothing");
    expect(!player::send_message(go, "OnHit", nullptr, 0), "and with RequireReceiver says so");
    expect(!player::send_message(nullptr, "OnHit", nullptr, 1), "no GameObject: nothing");
    log_flush();
    std::ifstream in("send_message_test.log");
    std::stringstream text;
    text << in.rdbuf();
    expect(count_lines(text.str(), "SendMessage OnHit has no receiver!") == 3,
           "RequireReceiver with no receiver logs Unity's error every time, an inactive target's too");
    expect(count_lines(text.str(), "SendMessage OnQuiet") == 0, "DontRequireReceiver logs nothing");

    for (const char* family : {"UnityEngine.GameObject::BroadcastMessage_Injected", "UnityEngine.GameObject::SendMessageUpwards_Injected",
                               "UnityEngine.Component::SendMessage_Injected", "UnityEngine.Component::BroadcastMessage_Injected",
                               "UnityEngine.Component::SendMessageUpwards_Injected"}) {
        const std::string sig = std::string(family) +
                                "(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Object,UnityEngine.SendMessageOptions)";
        expect(icalls::registered_for_test(sig.c_str()) != nullptr, family);
    }

    auto created = reinterpret_cast<void (*)(intptr_t)>(
        icalls::registered_for_test("UnityEngine.MonoBehaviour::OnCancellationTokenCreated_Injected(System.IntPtr)"));
    expect(created != nullptr, "MonoBehaviour.OnCancellationTokenCreated is registered");
    auto* mb = new MonoBehaviour();
    expect(!mb->cancellation_token_created.load(), "a script has no destroy token until one is asked for");
    if (created) created(reinterpret_cast<intptr_t>(mb));
    expect(mb->cancellation_token_created.load(), "OnCancellationTokenCreated marks the script for RaiseCancellation on destroy");
    // A token first asked for after the destroy raised the script's (OnDestroy, a cancel callback): not left pending.
    auto* late = new MonoBehaviour();
    late->destroying = true;
    late->cancellation_raised = true;
    if (created) created(reinterpret_cast<intptr_t>(late));
    expect(!late->cancellation_token_created.load(), "a token asked for after the destroy raised it is raised at once");

    // Regression tests with a minimal fake IL2CPP table:
    // - SendMessageUpwards snapshots ancestors before calling receivers (reparenting inside a receiver still delivers
    //   to the original ancestors);
    // - raise_cancellation does not cache a null MethodInfo forever before managed::classes.mono_behaviour is set;
    // - send_destroy re-checks destroyed / on_destroy_sent after raise_cancellation.
    {
        struct FakeClass;
        struct FakeMethod {
            const char* name;
            Il2CppClass* klass;
            uint32_t argc = 0;
            FakeClass* param_cls = nullptr;
            const char* tag = nullptr;
        };
        struct FakeClass {
            const char* name;
            std::vector<FakeMethod> methods;
            FakeClass* parent = nullptr;
        };
        struct FakeObject {
            FakeClass* klass;
            MonoBehaviour* native;
        };

        static FakeClass mb_base_cls{"MonoBehaviour", {{"RaiseCancellation", nullptr}}};
        mb_base_cls.methods[0].klass = reinterpret_cast<Il2CppClass*>(&mb_base_cls);
        static FakeClass value_cls{"Value", {}};
        static FakeClass wrong_cls{"WrongValue", {}};
        static FakeClass ping_cls{"PingReceiver",
                                  {{"OnPing", nullptr, 0, nullptr, nullptr},
                                   {"OnValue", nullptr, 1, &value_cls, nullptr}}};
        for (auto& method : ping_cls.methods) method.klass = reinterpret_cast<Il2CppClass*>(&ping_cls);
        static FakeObject payload{&value_cls, nullptr};
        static FakeObject wrong_payload{&wrong_cls, nullptr};
        static FakeClass destroy_cls{"DestroyScript", {{"OnDestroy", nullptr}}};
        destroy_cls.methods[0].klass = reinterpret_cast<Il2CppClass*>(&destroy_cls);

        // Single-slot SendMessage resolution classes (base + derived, declaration order).
        static FakeClass slot_base_cls{
            "SlotBase",
            {{"BaseOnly", nullptr, 1, &value_cls, "Base.BaseOnly(V)"},
             {"Shadowed", nullptr, 1, &value_cls, "Base.Shadowed(V)"}}};
        for (auto& method : slot_base_cls.methods) method.klass = reinterpret_cast<Il2CppClass*>(&slot_base_cls);
        static FakeClass slot_derived_cls{
            "SlotDerived",
            {{"NoArgFirst", nullptr, 0, nullptr, "D.NoArgFirst()"},
             {"NoArgFirst", nullptr, 1, &value_cls, "D.NoArgFirst(V)"},
             {"ArgFirst", nullptr, 1, &value_cls, "D.ArgFirst(V)"},
             {"ArgFirst", nullptr, 0, nullptr, "D.ArgFirst()"},
             {"Shadowed", nullptr, 0, nullptr, "D.Shadowed()"}},
            &slot_base_cls};
        for (auto& method : slot_derived_cls.methods) method.klass = reinterpret_cast<Il2CppClass*>(&slot_derived_cls);

        static std::vector<std::string> g_calls;
        static Transform* g_reparent_on_ping = nullptr;
        static MonoBehaviour* g_destroy_in_cancel = nullptr;
        static int g_on_destroy_calls = 0;
        static int g_raise_cancel_calls = 0;

        il2cpp::il2cpp_class_get_name = [](Il2CppClass* k) -> const char* {
            return k ? reinterpret_cast<FakeClass*>(k)->name : "";
        };
        il2cpp::il2cpp_class_get_namespace = [](Il2CppClass*) -> const char* { return ""; };
        il2cpp::il2cpp_class_get_parent = [](Il2CppClass* k) -> Il2CppClass* {
            return k ? reinterpret_cast<Il2CppClass*>(reinterpret_cast<FakeClass*>(k)->parent) : nullptr;
        };
        il2cpp::il2cpp_class_is_subclass_of = [](Il2CppClass* k, Il2CppClass* base, bool) -> bool {
            for (auto* c = reinterpret_cast<FakeClass*>(k); c; c = c->parent)
                if (reinterpret_cast<Il2CppClass*>(c) == base) return true;
            return false;
        };
        il2cpp::il2cpp_class_get_declaring_type = [](Il2CppClass*) -> Il2CppClass* { return nullptr; };
        il2cpp::il2cpp_class_get_methods = [](Il2CppClass* k, void** iter) -> const MethodInfo* {
            if (!k || !iter) return nullptr;
            auto* fc = reinterpret_cast<FakeClass*>(k);
            size_t idx = reinterpret_cast<uintptr_t>(*iter);
            if (idx >= fc->methods.size()) return nullptr;
            *iter = reinterpret_cast<void*>(uintptr_t(idx + 1));
            return reinterpret_cast<const MethodInfo*>(&fc->methods[idx]);
        };
        il2cpp::il2cpp_class_get_method_from_name = [](Il2CppClass* k, const char* name, int argc) -> const MethodInfo* {
            if (!k || !name) return nullptr;
            auto* fc = reinterpret_cast<FakeClass*>(k);
            for (auto& m : fc->methods)
                if (std::strcmp(m.name, name) == 0 && (argc < 0 || int(m.argc) == argc))
                    return reinterpret_cast<const MethodInfo*>(&m);
            return nullptr;
        };
        il2cpp::il2cpp_method_get_name = [](const MethodInfo* m) -> const char* {
            return m ? reinterpret_cast<const FakeMethod*>(m)->name : "";
        };
        il2cpp::il2cpp_method_get_param_count = [](const MethodInfo* m) -> uint32_t {
            return m ? reinterpret_cast<const FakeMethod*>(m)->argc : 0;
        };
        il2cpp::il2cpp_method_get_param = [](const MethodInfo* m, uint32_t) {
            auto* fm = reinterpret_cast<const FakeMethod*>(m);
            return reinterpret_cast<const Il2CppType*>(fm && fm->param_cls ? fm->param_cls : &value_cls);
        };
        il2cpp::il2cpp_type_is_byref = [](const Il2CppType*) { return false; };
        il2cpp::il2cpp_class_from_type = [](const Il2CppType* t) {
            return reinterpret_cast<Il2CppClass*>(const_cast<Il2CppType*>(t));
        };
        il2cpp::il2cpp_class_is_valuetype = [](const Il2CppClass*) { return false; };
        il2cpp::il2cpp_string_chars = [](Il2CppString* s) { return reinterpret_cast<Il2CppChar*>(s); };
        il2cpp::il2cpp_string_length = [](Il2CppString* s) -> int32_t {
            return int32_t(std::char_traits<Il2CppChar>::length(il2cpp::il2cpp_string_chars(s)));
        };
        il2cpp::il2cpp_method_is_instance = [](const MethodInfo*) -> bool { return true; };
        il2cpp::il2cpp_method_get_class = [](const MethodInfo* m) -> Il2CppClass* {
            return m ? reinterpret_cast<const FakeMethod*>(m)->klass : nullptr;
        };
        il2cpp::il2cpp_gc_alloc_fixed = [](size_t size) -> void* { return std::calloc(1, size); };
        il2cpp::il2cpp_gc_wbarrier_set_field = [](Il2CppObject*, void** target, void* value) { *target = value; };
        il2cpp::il2cpp_gchandle_new = [](Il2CppObject* obj, bool) -> Il2CppGCHandle {
            return reinterpret_cast<Il2CppGCHandle>(obj);
        };
        il2cpp::il2cpp_gchandle_get_target = [](Il2CppGCHandle h) -> Il2CppObject* {
            return reinterpret_cast<Il2CppObject*>(h);
        };
        il2cpp::il2cpp_gchandle_free = [](Il2CppGCHandle) {};
        il2cpp::il2cpp_object_get_class = [](Il2CppObject* obj) -> Il2CppClass* {
            return obj ? reinterpret_cast<Il2CppClass*>(reinterpret_cast<FakeObject*>(obj)->klass) : nullptr;
        };
        il2cpp::il2cpp_runtime_invoke = [](const MethodInfo* m, void* obj, void** args, Il2CppException** exc) -> Il2CppObject* {
            if (exc) *exc = nullptr;
            auto* fm = reinterpret_cast<const FakeMethod*>(m);
            auto* fo = static_cast<FakeObject*>(obj);
            if (!fm || !fo || !fo->native) return nullptr;
            if (fm->tag) {
                g_calls.push_back(fm->tag);
            } else if (std::strcmp(fm->name, "OnValue") == 0) {
                expect(args && args[0] == &payload, "direct message preserves the managed payload");
                g_calls.push_back(fo->native->game_object->name.str());
            } else if (std::strcmp(fm->name, "OnPing") == 0) {
                g_calls.push_back(fo->native->game_object ? fo->native->game_object->name.str() : "?");
                if (g_reparent_on_ping && fo->native->game_object && fo->native->game_object->transform() == g_reparent_on_ping)
                    g_reparent_on_ping->set_parent(nullptr);
            } else if (std::strcmp(fm->name, "RaiseCancellation") == 0) {
                g_raise_cancel_calls++;
                if (g_destroy_in_cancel && fo->native == g_destroy_in_cancel)
                    fo->native->on_destroy_sent = true;
            } else if (std::strcmp(fm->name, "OnDestroy") == 0) {
                g_on_destroy_calls++;
            }
            return nullptr;
        };

        // D2: SendMessageUpwards with reparenting inside the leaf receiver.
        auto make_node = [&](const char* nm, FakeClass* cls) {
            auto* g = new GameObject();
            g->name = nm;
            g->set_active_self(true);
            auto* t = new Transform();
            g->add_component(t);
            auto* b = new MonoBehaviour();
            b->managed_class = reinterpret_cast<Il2CppClass*>(cls);
            auto* fo = new FakeObject{cls, b};
            managed::bind_wrapper(b, reinterpret_cast<Il2CppObject*>(fo));
            g->add_component(b);
            return std::pair<GameObject*, Transform*>{g, t};
        };
        auto [root_go, root_t] = make_node("Root", &ping_cls);
        auto [mid_go, mid_t] = make_node("Mid", &ping_cls);
        auto [leaf_go, leaf_t] = make_node("Leaf", &ping_cls);
        mid_t->set_parent(root_t);
        leaf_t->set_parent(mid_t);

        // Unity 2020 passes a managed receiver (m_CachedPtr at offset zero here) and a managed string.
        auto direct = [&](const char* family, Object* receiver, const char* method, std::vector<std::string> expected) {
            const std::string sig = std::string("UnityEngine.") + family + "::" + method +
                                    "(System.String,System.Object,UnityEngine.SendMessageOptions)";
            using Send = void (*)(Il2CppObject*, Il2CppString*, Il2CppObject*, int32_t);
            auto send = reinterpret_cast<Send>(icalls::registered_for_test(sig.c_str()));
            intptr_t self = reinterpret_cast<intptr_t>(receiver);
            Il2CppChar name[] = {'O', 'n', 'V', 'a', 'l', 'u', 'e', 0};
            g_calls.clear();
            if (send) send(reinterpret_cast<Il2CppObject*>(&self), reinterpret_cast<Il2CppString*>(name),
                           reinterpret_cast<Il2CppObject*>(&payload), 0);
            expect(g_calls == expected, sig.c_str());
        };
        direct("GameObject", mid_go, "SendMessage", {"Mid"});
        direct("Component", mid_t, "SendMessage", {"Mid"});
        direct("GameObject", leaf_go, "SendMessageUpwards", {"Leaf", "Mid", "Root"});
        direct("Component", leaf_t, "SendMessageUpwards", {"Leaf", "Mid", "Root"});
        direct("GameObject", root_go, "BroadcastMessage", {"Root", "Mid", "Leaf"});
        direct("Component", root_t, "BroadcastMessage", {"Root", "Mid", "Leaf"});

        g_reparent_on_ping = leaf_t;
        g_calls.clear();
        auto send_up = reinterpret_cast<void (*)(intptr_t, managed::ManagedSpanWrapper*, Il2CppObject*, int32_t)>(
            icalls::registered_for_test(
                "UnityEngine.GameObject::SendMessageUpwards_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Object,UnityEngine.SendMessageOptions)"));
        if (send_up) {
            const char16_t msg[] = u"OnPing";
            managed::ManagedSpanWrapper span{const_cast<char16_t*>(msg), 6};
            send_up(reinterpret_cast<intptr_t>(leaf_go), &span, nullptr, 1);
        }
        g_reparent_on_ping = nullptr;
        expect(g_calls.size() == 3 && g_calls[0] == "Leaf" && g_calls[1] == "Mid" && g_calls[2] == "Root",
               "SendMessageUpwards snapshots ancestors so reparenting in a receiver does not skip parents");

        // D3a: raise_cancellation called before managed::classes.mono_behaviour is set must not cache null forever.
        managed::classes.mono_behaviour = nullptr;
        auto [early_go, early_t] = make_node("EarlyCancel", &destroy_cls);
        (void)early_t;
        auto* early_mb = static_cast<MonoBehaviour*>(early_go->components[1]);
        early_mb->cancellation_token_created.store(true);
        player::destroy_immediate(early_go);
        expect(g_raise_cancel_calls == 0, "before mono_behaviour class is set, RaiseCancellation cannot run yet");

        managed::classes.mono_behaviour = reinterpret_cast<Il2CppClass*>(&mb_base_cls);
        auto [late_go, late_t] = make_node("LateCancel", &destroy_cls);
        (void)late_t;
        auto* late_mb = static_cast<MonoBehaviour*>(late_go->components[1]);
        late_mb->cancellation_token_created.store(true);
        player::destroy_immediate(late_go);
        expect(g_raise_cancel_calls == 1,
               "raise_cancellation resolves RaiseCancellation once managed::classes.mono_behaviour is set");

        // D3b: send_destroy must re-check destroyed || on_destroy_sent after raise_cancellation.
        g_on_destroy_calls = 0;
        auto [reent_go, reent_t] = make_node("ReentDestroy", &destroy_cls);
        (void)reent_t;
        auto* reent_mb = static_cast<MonoBehaviour*>(reent_go->components[1]);
        reent_mb->did_awake = true;
        reent_mb->cancellation_token_created.store(true);
        g_destroy_in_cancel = reent_mb;
        player::destroy_immediate(reent_go);
        g_destroy_in_cancel = nullptr;
        expect(g_on_destroy_calls == 0,
               "send_destroy re-checks on_destroy_sent after raise_cancellation and does not send OnDestroy twice");

        // Unity single-slot SendMessage method resolution (first 0- or 1-arg method per class level decides).
        auto [slot_go, slot_t] = make_node("SlotTarget", &slot_derived_cls);
        (void)slot_t;
        g_calls.clear();
        expect(player::send_message(slot_go, "NoArgFirst", reinterpret_cast<Il2CppObject*>(&payload), 1) &&
                   g_calls == std::vector<std::string>{"D.NoArgFirst()"},
               "single-slot: 0-arg declared before 1-arg wins even when a matching value is passed");
        g_calls.clear();
        expect(player::send_message(slot_go, "NoArgFirst", nullptr, 1) &&
                   g_calls == std::vector<std::string>{"D.NoArgFirst()"},
               "single-slot: 0-arg declared first matches null argument");
        g_calls.clear();
        expect(player::send_message(slot_go, "ArgFirst", reinterpret_cast<Il2CppObject*>(&payload), 1) &&
                   g_calls == std::vector<std::string>{"D.ArgFirst(V)"},
               "single-slot: 1-arg declared first matches compatible payload");
        g_calls.clear();
        expect(!player::send_message(slot_go, "ArgFirst", nullptr, 1) && g_calls.empty(),
               "single-slot: 1-arg declared first fails with null rather than falling back to a later 0-arg overload");
        g_calls.clear();
        expect(!player::send_message(slot_go, "ArgFirst", reinterpret_cast<Il2CppObject*>(&wrong_payload), 1) &&
                   g_calls.empty(),
               "single-slot: 1-arg declared first rejects incompatible payload without falling back");
        g_calls.clear();
        expect(player::send_message(slot_go, "Shadowed", reinterpret_cast<Il2CppObject*>(&payload), 1) &&
                   g_calls == std::vector<std::string>{"D.Shadowed()"},
               "single-slot: derived 0-arg shadows base 1-arg even when a matching value is passed");
        g_calls.clear();
        expect(player::send_message(slot_go, "BaseOnly", reinterpret_cast<Il2CppObject*>(&payload), 1) &&
                   g_calls == std::vector<std::string>{"Base.BaseOnly(V)"},
               "single-slot: class level without the method name defers to base class");
    }

    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}

// GameObject.SendMessage and MonoBehaviour.OnCancellationTokenCreated (bindings/core.cpp, player::send_message), the
// parts that need no managed runtime: SendMessage reaches no inactive GameObject and reports a missing receiver once
// per name; OnCancellationTokenCreated marks the script so its destroy cancels the token (MonoBehaviour.RaiseCancellation,
// which tests/dn2cpp/native_invokers_test.py checks a dn2cpp build can call). Headless.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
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
#include "test_runner.h"

using namespace radical;

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    std::fflush(stdout);
    if (!ok) g_failures++;
}

int count_lines(const std::string& text, const std::string& needle) {
    int n = 0;
    for (size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1)) n++;
    return n;
}

}  // namespace

RADICAL_TEST_MAIN() {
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

    // Numeric argument coercion for SendMessage / SendMessageUpwards / BroadcastMessage / StartCoroutine(string, object).
    {
        struct NClass;
        struct NType {
            int type_enum = IL2CPP_TYPE_CLASS;
            NClass* klass = nullptr;
        };
        struct NMethod {
            const char* name = nullptr;
            Il2CppClass* klass = nullptr;
            uint32_t argc = 0;
            const NType* param_type = nullptr;
            const NType* ret_type = nullptr;
            int id = 0;
        };
        struct NClass {
            const char* ns = "";
            const char* name = "";
            bool is_valuetype = false;
            bool is_enum = false;
            const NType* enum_base = nullptr;
            NType byval{};
            NClass* parent = nullptr;
            std::vector<NMethod> methods;
        };
        struct NObject {
            MonoBehaviour* native = nullptr;  // offset 0: matches default g_cached_ptr_offset
            NClass* klass = nullptr;
            uint8_t inline_bool = 0;  // at offset 2*sizeof(void*) == managed::object_header_size()
            void* unbox_ptr = nullptr;
            int32_t coro_arg = 0;
        };

        auto init_cls = [](NClass& c, const char* ns, const char* name, int type_enum, bool is_vt,
                           NClass* parent = nullptr, bool is_enum = false, const NType* enum_base = nullptr) {
            c.ns = ns;
            c.name = name;
            c.is_valuetype = is_vt;
            c.is_enum = is_enum;
            c.enum_base = enum_base;
            c.parent = parent;
            c.byval = {type_enum, &c};
        };

        static NClass cls_object, cls_valuetype, cls_string, cls_unity_obj, cls_custom_struct;
        static NClass cls_bool, cls_char;
        static NClass cls_i1, cls_u1, cls_i2, cls_u2, cls_i4, cls_u4, cls_i8, cls_u8, cls_r4, cls_r8;
        static NClass cls_enum_a, cls_enum_b, cls_enum_u1;
        static NClass cls_ienumerator, cls_fake_enum;
        static NClass cls_mb_base, cls_receiver;

        init_cls(cls_object, "System", "Object", IL2CPP_TYPE_OBJECT, false);
        init_cls(cls_valuetype, "System", "ValueType", IL2CPP_TYPE_CLASS, false, &cls_object);
        init_cls(cls_string, "System", "String", IL2CPP_TYPE_STRING, false, &cls_object);
        init_cls(cls_unity_obj, "UnityEngine", "Object", IL2CPP_TYPE_CLASS, false, &cls_object);
        init_cls(cls_custom_struct, "Test", "CustomStruct", IL2CPP_TYPE_VALUETYPE, true, &cls_valuetype);
        init_cls(cls_bool, "System", "Boolean", IL2CPP_TYPE_BOOLEAN, true, &cls_valuetype);
        init_cls(cls_char, "System", "Char", IL2CPP_TYPE_CHAR, true, &cls_valuetype);
        init_cls(cls_i1, "System", "SByte", IL2CPP_TYPE_I1, true, &cls_valuetype);
        init_cls(cls_u1, "System", "Byte", IL2CPP_TYPE_U1, true, &cls_valuetype);
        init_cls(cls_i2, "System", "Int16", IL2CPP_TYPE_I2, true, &cls_valuetype);
        init_cls(cls_u2, "System", "UInt16", IL2CPP_TYPE_U2, true, &cls_valuetype);
        init_cls(cls_i4, "System", "Int32", IL2CPP_TYPE_I4, true, &cls_valuetype);
        init_cls(cls_u4, "System", "UInt32", IL2CPP_TYPE_U4, true, &cls_valuetype);
        init_cls(cls_i8, "System", "Int64", IL2CPP_TYPE_I8, true, &cls_valuetype);
        init_cls(cls_u8, "System", "UInt64", IL2CPP_TYPE_U8, true, &cls_valuetype);
        init_cls(cls_r4, "System", "Single", IL2CPP_TYPE_R4, true, &cls_valuetype);
        init_cls(cls_r8, "System", "Double", IL2CPP_TYPE_R8, true, &cls_valuetype);
        init_cls(cls_enum_a, "Test", "EnumA", IL2CPP_TYPE_VALUETYPE, true, &cls_valuetype, true, &cls_i4.byval);
        init_cls(cls_enum_b, "Test", "EnumB", IL2CPP_TYPE_VALUETYPE, true, &cls_valuetype, true, &cls_i4.byval);
        init_cls(cls_enum_u1, "Test", "EnumByte", IL2CPP_TYPE_VALUETYPE, true, &cls_valuetype, true, &cls_u1.byval);
        init_cls(cls_ienumerator, "System.Collections", "IEnumerator", IL2CPP_TYPE_CLASS, false, &cls_object);
        init_cls(cls_fake_enum, "Test", "FakeEnumerator", IL2CPP_TYPE_CLASS, false, &cls_ienumerator);
        init_cls(cls_mb_base, "UnityEngine", "MonoBehaviour", IL2CPP_TYPE_CLASS, false, &cls_unity_obj);
        init_cls(cls_receiver, "Test", "NumericReceiver", IL2CPP_TYPE_CLASS, false, &cls_mb_base);

        enum MethodId {
            M_MoveNext = 1,
            M_GetCurrent,
            M_TakeI4,
            M_TakeU4,
            M_TakeI8,
            M_TakeU8,
            M_TakeI1,
            M_TakeU1,
            M_TakeI2,
            M_TakeU2,
            M_TakeR4,
            M_TakeR8,
            M_TakeBool,
            M_TakeChar,
            M_TakeString,
            M_TakeObject,
            M_TakeEnumA,
            M_TakeEnumU1,
            M_TakeZero,
            M_CoroI4,
        };

        cls_fake_enum.methods = {
            {"MoveNext", reinterpret_cast<Il2CppClass*>(&cls_fake_enum), 0, nullptr, &cls_bool.byval, M_MoveNext},
            {"get_Current", reinterpret_cast<Il2CppClass*>(&cls_fake_enum), 0, nullptr, &cls_object.byval, M_GetCurrent},
        };
        cls_receiver.methods = {
            {"TakeI4", reinterpret_cast<Il2CppClass*>(&cls_receiver), 1, &cls_i4.byval, nullptr, M_TakeI4},
            {"TakeU4", reinterpret_cast<Il2CppClass*>(&cls_receiver), 1, &cls_u4.byval, nullptr, M_TakeU4},
            {"TakeI8", reinterpret_cast<Il2CppClass*>(&cls_receiver), 1, &cls_i8.byval, nullptr, M_TakeI8},
            {"TakeU8", reinterpret_cast<Il2CppClass*>(&cls_receiver), 1, &cls_u8.byval, nullptr, M_TakeU8},
            {"TakeI1", reinterpret_cast<Il2CppClass*>(&cls_receiver), 1, &cls_i1.byval, nullptr, M_TakeI1},
            {"TakeU1", reinterpret_cast<Il2CppClass*>(&cls_receiver), 1, &cls_u1.byval, nullptr, M_TakeU1},
            {"TakeI2", reinterpret_cast<Il2CppClass*>(&cls_receiver), 1, &cls_i2.byval, nullptr, M_TakeI2},
            {"TakeU2", reinterpret_cast<Il2CppClass*>(&cls_receiver), 1, &cls_u2.byval, nullptr, M_TakeU2},
            {"TakeR4", reinterpret_cast<Il2CppClass*>(&cls_receiver), 1, &cls_r4.byval, nullptr, M_TakeR4},
            {"TakeR8", reinterpret_cast<Il2CppClass*>(&cls_receiver), 1, &cls_r8.byval, nullptr, M_TakeR8},
            {"TakeBool", reinterpret_cast<Il2CppClass*>(&cls_receiver), 1, &cls_bool.byval, nullptr, M_TakeBool},
            {"TakeChar", reinterpret_cast<Il2CppClass*>(&cls_receiver), 1, &cls_char.byval, nullptr, M_TakeChar},
            {"TakeString", reinterpret_cast<Il2CppClass*>(&cls_receiver), 1, &cls_string.byval, nullptr, M_TakeString},
            {"TakeObject", reinterpret_cast<Il2CppClass*>(&cls_receiver), 1, &cls_object.byval, nullptr, M_TakeObject},
            {"TakeEnumA", reinterpret_cast<Il2CppClass*>(&cls_receiver), 1, &cls_enum_a.byval, nullptr, M_TakeEnumA},
            {"TakeEnumU1", reinterpret_cast<Il2CppClass*>(&cls_receiver), 1, &cls_enum_u1.byval, nullptr, M_TakeEnumU1},
            {"TakeZero", reinterpret_cast<Il2CppClass*>(&cls_receiver), 0, nullptr, nullptr, M_TakeZero},
            {"CoroI4", reinterpret_cast<Il2CppClass*>(&cls_receiver), 1, &cls_i4.byval, &cls_ienumerator.byval, M_CoroI4},
        };

        static int32_t g_last_i4 = 0;
        static uint32_t g_last_u4 = 0;
        static int64_t g_last_i8 = 0;
        static uint64_t g_last_u8 = 0;
        static int8_t g_last_i1 = 0;
        static uint8_t g_last_u1 = 0;
        static int16_t g_last_i2 = 0;
        static uint16_t g_last_u2 = 0;
        static float g_last_r4 = 0.0f;
        static double g_last_r8 = 0.0;
        static void* g_last_arg_ptr = nullptr;
        static int g_call_count = 0;
        static int g_coro_movenext_count = 0;
        static int32_t g_coro_received_i4 = 0;
        static std::vector<std::pair<std::string, int32_t>> g_hier_i4;
        static bool g_bool_false = false;
        static NObject g_boxed_false{nullptr, &cls_bool, 0, &g_bool_false, 0};
        static NObject g_coro_instance{nullptr, &cls_fake_enum, 0, nullptr, 0};

        managed::classes.mono_behaviour = reinterpret_cast<Il2CppClass*>(&cls_mb_base);
        il2cpp::il2cpp_class_get_name = [](Il2CppClass* k) -> const char* {
            return k ? reinterpret_cast<NClass*>(k)->name : "";
        };
        il2cpp::il2cpp_class_get_namespace = [](Il2CppClass* k) -> const char* {
            return k ? reinterpret_cast<NClass*>(k)->ns : "";
        };
        il2cpp::il2cpp_class_get_parent = [](Il2CppClass* k) -> Il2CppClass* {
            return k ? reinterpret_cast<Il2CppClass*>(reinterpret_cast<NClass*>(k)->parent) : nullptr;
        };
        il2cpp::il2cpp_class_is_subclass_of = [](Il2CppClass* k, Il2CppClass* base, bool) -> bool {
            for (auto* c = reinterpret_cast<NClass*>(k); c; c = c->parent)
                if (reinterpret_cast<Il2CppClass*>(c) == base) return true;
            return false;
        };
        il2cpp::il2cpp_class_get_declaring_type = [](Il2CppClass*) -> Il2CppClass* { return nullptr; };
        il2cpp::il2cpp_class_get_methods = [](Il2CppClass* k, void** iter) -> const MethodInfo* {
            if (!k || !iter) return nullptr;
            auto* nc = reinterpret_cast<NClass*>(k);
            size_t idx = reinterpret_cast<uintptr_t>(*iter);
            if (idx >= nc->methods.size()) return nullptr;
            *iter = reinterpret_cast<void*>(uintptr_t(idx + 1));
            return reinterpret_cast<const MethodInfo*>(&nc->methods[idx]);
        };
        il2cpp::il2cpp_class_get_method_from_name = [](Il2CppClass* k, const char* name, int argc) -> const MethodInfo* {
            if (!k || !name) return nullptr;
            auto* nc = reinterpret_cast<NClass*>(k);
            for (auto& m : nc->methods)
                if (std::strcmp(m.name, name) == 0 && (argc < 0 || int(m.argc) == argc))
                    return reinterpret_cast<const MethodInfo*>(&m);
            return nullptr;
        };
        il2cpp::il2cpp_method_get_name = [](const MethodInfo* m) -> const char* {
            return m ? reinterpret_cast<const NMethod*>(m)->name : "";
        };
        il2cpp::il2cpp_method_get_param_count = [](const MethodInfo* m) -> uint32_t {
            return m ? reinterpret_cast<const NMethod*>(m)->argc : 0;
        };
        il2cpp::il2cpp_method_get_param = [](const MethodInfo* m, uint32_t) -> const Il2CppType* {
            auto* nm = reinterpret_cast<const NMethod*>(m);
            return nm ? reinterpret_cast<const Il2CppType*>(nm->param_type) : nullptr;
        };
        il2cpp::il2cpp_method_get_return_type = [](const MethodInfo* m) -> const Il2CppType* {
            auto* nm = reinterpret_cast<const NMethod*>(m);
            return nm ? reinterpret_cast<const Il2CppType*>(nm->ret_type) : nullptr;
        };
        il2cpp::il2cpp_method_is_instance = [](const MethodInfo*) -> bool { return true; };
        il2cpp::il2cpp_method_get_class = [](const MethodInfo* m) -> Il2CppClass* {
            return m ? reinterpret_cast<const NMethod*>(m)->klass : nullptr;
        };
        il2cpp::il2cpp_type_is_byref = [](const Il2CppType*) { return false; };
        il2cpp::il2cpp_type_get_type = [](const Il2CppType* t) -> int {
            return t ? reinterpret_cast<const NType*>(t)->type_enum : IL2CPP_TYPE_VOID;
        };
        il2cpp::il2cpp_class_from_type = [](const Il2CppType* t) -> Il2CppClass* {
            return t ? reinterpret_cast<Il2CppClass*>(reinterpret_cast<const NType*>(t)->klass) : nullptr;
        };
        il2cpp::il2cpp_class_get_type = [](Il2CppClass* k) -> const Il2CppType* {
            return k ? reinterpret_cast<const Il2CppType*>(&reinterpret_cast<NClass*>(k)->byval) : nullptr;
        };
        il2cpp::il2cpp_class_is_valuetype = [](const Il2CppClass* k) -> bool {
            return k && reinterpret_cast<const NClass*>(k)->is_valuetype;
        };
        il2cpp::il2cpp_class_is_enum = [](const Il2CppClass* k) -> bool {
            return k && reinterpret_cast<const NClass*>(k)->is_enum;
        };
        il2cpp::il2cpp_class_enum_basetype = [](Il2CppClass* k) -> const Il2CppType* {
            return k ? reinterpret_cast<const Il2CppType*>(reinterpret_cast<NClass*>(k)->enum_base) : nullptr;
        };
        il2cpp::il2cpp_object_get_class = [](Il2CppObject* obj) -> Il2CppClass* {
            return obj ? reinterpret_cast<Il2CppClass*>(reinterpret_cast<NObject*>(obj)->klass) : nullptr;
        };
        il2cpp::il2cpp_object_unbox = [](Il2CppObject* obj) -> void* {
            return obj ? reinterpret_cast<NObject*>(obj)->unbox_ptr : nullptr;
        };
        il2cpp::il2cpp_runtime_invoke = [](const MethodInfo* m, void* obj, void** args, Il2CppException** exc) -> Il2CppObject* {
            if (exc) *exc = nullptr;
            auto* nm = reinterpret_cast<const NMethod*>(m);
            auto* no = static_cast<NObject*>(obj);
            if (!nm || !no) return nullptr;
            g_last_arg_ptr = args ? args[0] : nullptr;
            if (nm->id == M_MoveNext) {
                g_coro_movenext_count++;
                g_coro_received_i4 = no->coro_arg;
                return reinterpret_cast<Il2CppObject*>(&g_boxed_false);
            }
            if (nm->id == M_GetCurrent) return nullptr;
            g_call_count++;
            switch (nm->id) {
                case M_TakeI4:
                case M_TakeEnumA:
                    std::memcpy(&g_last_i4, args[0], sizeof(int32_t));
                    if (no->native && no->native->game_object)
                        g_hier_i4.emplace_back(no->native->game_object->name.str(), g_last_i4);
                    break;
                case M_TakeU4: std::memcpy(&g_last_u4, args[0], sizeof(uint32_t)); break;
                case M_TakeI8: std::memcpy(&g_last_i8, args[0], sizeof(int64_t)); break;
                case M_TakeU8: std::memcpy(&g_last_u8, args[0], sizeof(uint64_t)); break;
                case M_TakeI1: std::memcpy(&g_last_i1, args[0], sizeof(int8_t)); break;
                case M_TakeU1:
                case M_TakeEnumU1: std::memcpy(&g_last_u1, args[0], sizeof(uint8_t)); break;
                case M_TakeI2: std::memcpy(&g_last_i2, args[0], sizeof(int16_t)); break;
                case M_TakeU2: std::memcpy(&g_last_u2, args[0], sizeof(uint16_t)); break;
                case M_TakeR4: std::memcpy(&g_last_r4, args[0], sizeof(float)); break;
                case M_TakeR8: std::memcpy(&g_last_r8, args[0], sizeof(double)); break;
                case M_CoroI4: {
                    int32_t v = 0;
                    std::memcpy(&v, args[0], sizeof(int32_t));
                    g_coro_instance.coro_arg = v;
                    return reinterpret_cast<Il2CppObject*>(&g_coro_instance);
                }
                default: break;
            }
            return nullptr;
        };

        auto make_receiver = [&](const char* nm) {
            auto* g = new GameObject();
            g->name = nm;
            g->set_active_self(true);
            auto* t = new Transform();
            g->add_component(t);
            auto* b = new MonoBehaviour();
            b->managed_class = reinterpret_cast<Il2CppClass*>(&cls_receiver);
            auto* no = new NObject{b, &cls_receiver, 0, nullptr, 0};
            managed::bind_wrapper(b, reinterpret_cast<Il2CppObject*>(no));
            g->add_component(b);
            return std::tuple<GameObject*, Transform*, MonoBehaviour*>{g, t, b};
        };

        auto [n_root, n_root_t, n_root_mb] = make_receiver("NRoot");
        auto [n_mid, n_mid_t, n_mid_mb] = make_receiver("NMid");
        auto [n_leaf, n_leaf_t, n_leaf_mb] = make_receiver("NLeaf");
        (void)n_mid_mb;
        (void)n_leaf_mb;
        n_mid_t->set_parent(n_root_t);
        n_leaf_t->set_parent(n_mid_t);

        auto box_f32 = [&](float& v) { return NObject{nullptr, &cls_r4, 0, &v, 0}; };
        auto box_f64 = [&](double& v) { return NObject{nullptr, &cls_r8, 0, &v, 0}; };
        auto box_i32 = [&](int32_t& v) { return NObject{nullptr, &cls_i4, 0, &v, 0}; };
        auto box_u32 = [&](uint32_t& v) { return NObject{nullptr, &cls_u4, 0, &v, 0}; };
        auto box_i64 = [&](int64_t& v) { return NObject{nullptr, &cls_i8, 0, &v, 0}; };
        auto box_i8 = [&](int8_t& v) { return NObject{nullptr, &cls_i1, 0, &v, 0}; };
        auto box_u8 = [&](uint8_t& v) { return NObject{nullptr, &cls_u1, 0, &v, 0}; };
        auto box_i16 = [&](int16_t& v) { return NObject{nullptr, &cls_i2, 0, &v, 0}; };
        auto box_u16 = [&](uint16_t& v) { return NObject{nullptr, &cls_u2, 0, &v, 0}; };
        auto as_obj = [](NObject& o) { return reinterpret_cast<Il2CppObject*>(&o); };

        // 1. float -> int (iTween CleanArgs -> PlayMaker iTweenOnComplete(int) pattern, plus truncation & NaN/Inf/bounds).
        {
            float f = 5.0f;
            NObject bf = box_f32(f);
            g_last_i4 = -999;
            expect(player::send_message(n_root, "TakeI4", as_obj(bf), 1) && g_last_i4 == 5,
                   "numeric coercion: float 5.0f -> int32 5");

            f = -3.7f;
            expect(player::send_message(n_root, "TakeI4", as_obj(bf), 1) && g_last_i4 == -3,
                   "numeric coercion: float -3.7f -> int32 -3 (truncation toward zero)");

            f = 0.0f;
            expect(player::send_message(n_root, "TakeI4", as_obj(bf), 1) && g_last_i4 == 0,
                   "numeric coercion: float 0.0f -> int32 0");

            f = std::numeric_limits<float>::quiet_NaN();
            expect(player::send_message(n_root, "TakeI4", as_obj(bf), 1) && g_last_i4 == 0,
                   "numeric coercion: float NaN -> int32 0 (UB-free)");

            f = std::numeric_limits<float>::infinity();
            expect(player::send_message(n_root, "TakeI4", as_obj(bf), 1) &&
                       g_last_i4 == std::numeric_limits<int32_t>::max(),
                   "numeric coercion: float +Inf -> INT32_MAX (UB-free)");

            f = -std::numeric_limits<float>::infinity();
            expect(player::send_message(n_root, "TakeI4", as_obj(bf), 1) &&
                       g_last_i4 == std::numeric_limits<int32_t>::min(),
                   "numeric coercion: float -Inf -> INT32_MIN (UB-free)");

            f = 2147483648.0f;  // 2^31: rounds above INT32_MAX in float
            expect(player::send_message(n_root, "TakeI4", as_obj(bf), 1) &&
                       g_last_i4 == std::numeric_limits<int32_t>::max(),
                   "numeric coercion: float 2^31 -> INT32_MAX (UB-free upper boundary)");

            f = -0.5f;
            expect(player::send_message(n_root, "TakeU4", as_obj(bf), 1) && g_last_u4 == 0u,
                   "numeric coercion: float -0.5f -> uint32 0");

            f = 4294967296.0f;  // 2^32
            expect(player::send_message(n_root, "TakeU4", as_obj(bf), 1) &&
                       g_last_u4 == std::numeric_limits<uint32_t>::max(),
                   "numeric coercion: float 2^32 -> UINT32_MAX (UB-free)");
        }

        // 2. int -> float, double -> float, double -> int, int <-> long, byte/sbyte/short/ushort -> int/float.
        {
            int32_t i = 42;
            NObject bi = box_i32(i);
            g_last_r4 = 0.0f;
            expect(player::send_message(n_root, "TakeR4", as_obj(bi), 1) && g_last_r4 == 42.0f,
                   "numeric coercion: int32 42 -> float 42.0f");

            double d = 3.5;
            NObject bd = box_f64(d);
            expect(player::send_message(n_root, "TakeR4", as_obj(bd), 1) && g_last_r4 == 3.5f,
                   "numeric coercion: double 3.5 -> float 3.5f");

            d = 1e300;
            expect(player::send_message(n_root, "TakeR4", as_obj(bd), 1) && std::isinf(g_last_r4) && g_last_r4 > 0.0f,
                   "numeric coercion: double 1e300 -> float +Inf (UB-free)");

            d = -9.9;
            expect(player::send_message(n_root, "TakeI4", as_obj(bd), 1) && g_last_i4 == -9,
                   "numeric coercion: double -9.9 -> int32 -9");

            d = std::numeric_limits<double>::quiet_NaN();
            expect(player::send_message(n_root, "TakeI4", as_obj(bd), 1) && g_last_i4 == 0,
                   "numeric coercion: double NaN -> int32 0 (UB-free)");

            d = 0x1p63;
            expect(player::send_message(n_root, "TakeI8", as_obj(bd), 1) &&
                       g_last_i8 == std::numeric_limits<int64_t>::max(),
                   "numeric coercion: double 2^63 -> INT64_MAX (UB-free)");

            d = 0x1p64;
            expect(player::send_message(n_root, "TakeU8", as_obj(bd), 1) &&
                       g_last_u8 == std::numeric_limits<uint64_t>::max(),
                   "numeric coercion: double 2^64 -> UINT64_MAX (UB-free)");

            i = -42;
            expect(player::send_message(n_root, "TakeI8", as_obj(bi), 1) && g_last_i8 == -42,
                   "numeric coercion: int32 -42 -> int64 -42");

            int64_t l = 123456;
            NObject bl = box_i64(l);
            expect(player::send_message(n_root, "TakeI4", as_obj(bl), 1) && g_last_i4 == 123456,
                   "numeric coercion: int64 123456 -> int32 123456");

            uint8_t b = 200;
            NObject bb = box_u8(b);
            expect(player::send_message(n_root, "TakeI4", as_obj(bb), 1) && g_last_i4 == 200,
                   "numeric coercion: byte 200 -> int32 200");

            int8_t sb = -5;
            NObject bsb = box_i8(sb);
            expect(player::send_message(n_root, "TakeR4", as_obj(bsb), 1) && g_last_r4 == -5.0f,
                   "numeric coercion: sbyte -5 -> float -5.0f");

            int16_t s = -300;
            NObject bs = box_i16(s);
            expect(player::send_message(n_root, "TakeI4", as_obj(bs), 1) && g_last_i4 == -300,
                   "numeric coercion: int16 -300 -> int32 -300");

            uint16_t us = 60000;
            NObject bus = box_u16(us);
            expect(player::send_message(n_root, "TakeR4", as_obj(bus), 1) && g_last_r4 == 60000.0f,
                   "numeric coercion: uint16 60000 -> float 60000.0f");

            uint32_t u32 = 77;
            NObject bu32 = box_u32(u32);
            expect(player::send_message(n_root, "TakeR8", as_obj(bu32), 1) && g_last_r8 == 77.0,
                   "numeric coercion: uint32 77 -> double 77.0");
        }

        // 3. Exact match & cache isolation (same receiver & method called with different argument types).
        {
            int32_t exact_i = 777;
            NObject bi = box_i32(exact_i);
            expect(player::send_message(n_root, "TakeI4", as_obj(bi), 1) && g_last_i4 == 777 &&
                       g_last_arg_ptr == &exact_i,
                   "exact match: int32 -> int32 passes unboxed pointer directly without coercion");

            float f = 19.0f;
            NObject bf = box_f32(f);
            expect(player::send_message(n_root, "TakeI4", as_obj(bf), 1) && g_last_i4 == 19 &&
                       g_last_arg_ptr != &f,
                   "cache isolation: float -> int32 after int32 -> int32 still coerces into typed storage");

            expect(player::send_message(n_root, "TakeObject", as_obj(bf), 1) && g_last_arg_ptr == as_obj(bf),
                   "exact assignable match: boxed float -> System.Object stays boxed");
        }

        // 4. Enum underlying coercion (numeric <-> enum allowed; enumA -> enumB rejected; exact enum direct).
        {
            int32_t ea_val = 3;
            NObject bea{nullptr, &cls_enum_a, 0, &ea_val, 0};
            NObject beb{nullptr, &cls_enum_b, 0, &ea_val, 0};
            float f = 2.0f;
            NObject bf = box_f32(f);
            int32_t i = 4;
            NObject bi = box_i32(i);

            expect(player::send_message(n_root, "TakeEnumA", as_obj(bea), 1) && g_last_i4 == 3 &&
                       g_last_arg_ptr == &ea_val,
                   "enum exact match: EnumA -> EnumA passes unboxed directly");
            expect(player::send_message(n_root, "TakeEnumA", as_obj(bi), 1) && g_last_i4 == 4,
                   "enum coercion: int32 -> EnumA");
            expect(player::send_message(n_root, "TakeEnumA", as_obj(bf), 1) && g_last_i4 == 2,
                   "enum coercion: float -> EnumA");
            expect(player::send_message(n_root, "TakeEnumU1", as_obj(bf), 1) && g_last_u1 == 2,
                   "enum coercion: float -> byte-backed EnumByte");
            expect(player::send_message(n_root, "TakeI4", as_obj(bea), 1) && g_last_i4 == 3,
                   "enum coercion: EnumA -> int32");
            g_call_count = 0;
            expect(!player::send_message(n_root, "TakeEnumA", as_obj(beb), 1) && g_call_count == 0,
                   "enum safety: distinct EnumB -> EnumA is rejected");
        }

        // 5. Incompatible types still rejected; 0-param fallback still works.
        {
            NObject bstr{nullptr, &cls_string, 0, nullptr, 0};
            NObject bobj{nullptr, &cls_unity_obj, 0, nullptr, 0};
            NObject bstruct{nullptr, &cls_custom_struct, 0, nullptr, 0};
            bool bv = true;
            NObject bbool{nullptr, &cls_bool, 1, &bv, 0};
            uint16_t cv = 'A';
            NObject bchar{nullptr, &cls_char, 0, &cv, 0};
            int32_t iv = 1;
            NObject bi = box_i32(iv);
            float fv = 9.0f;
            NObject bf = box_f32(fv);

            g_call_count = 0;
            expect(!player::send_message(n_root, "TakeI4", as_obj(bstr), 1) && g_call_count == 0,
                   "reject string -> int32");
            expect(!player::send_message(n_root, "TakeI4", as_obj(bobj), 1) && g_call_count == 0,
                   "reject UnityEngine.Object -> int32");
            expect(!player::send_message(n_root, "TakeI4", as_obj(bstruct), 1) && g_call_count == 0,
                   "reject custom struct -> int32");
            expect(!player::send_message(n_root, "TakeI4", as_obj(bbool), 1) && g_call_count == 0,
                   "reject bool -> int32");
            expect(!player::send_message(n_root, "TakeBool", as_obj(bi), 1) && g_call_count == 0,
                   "reject int32 -> bool");
            expect(!player::send_message(n_root, "TakeI4", as_obj(bchar), 1) && g_call_count == 0,
                   "reject char -> int32");
            expect(!player::send_message(n_root, "TakeChar", as_obj(bi), 1) && g_call_count == 0,
                   "reject int32 -> char");
            expect(!player::send_message(n_root, "TakeString", as_obj(bi), 1) && g_call_count == 0,
                   "reject int32 -> string");
            expect(!player::send_message(n_root, "TakeI4", nullptr, 1) && g_call_count == 0,
                   "reject null -> int32");
            expect(player::send_message(n_root, "TakeZero", as_obj(bf), 1) && g_call_count == 1,
                   "0-param receiver accepts boxed float and ignores it");
        }

        // 6. SendMessageUpwards & BroadcastMessage with coerced float -> int.
        {
            auto send_up = reinterpret_cast<void (*)(intptr_t, managed::ManagedSpanWrapper*, Il2CppObject*, int32_t)>(
                icalls::registered_for_test(
                    "UnityEngine.GameObject::SendMessageUpwards_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Object,UnityEngine.SendMessageOptions)"));
            auto broadcast = reinterpret_cast<void (*)(intptr_t, managed::ManagedSpanWrapper*, Il2CppObject*, int32_t)>(
                icalls::registered_for_test(
                    "UnityEngine.GameObject::BroadcastMessage_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Object,UnityEngine.SendMessageOptions)"));
            const char16_t msg[] = u"TakeI4";
            managed::ManagedSpanWrapper span{const_cast<char16_t*>(msg), 6};
            float fv = 12.75f;
            NObject bf = box_f32(fv);

            g_hier_i4.clear();
            if (send_up) send_up(reinterpret_cast<intptr_t>(n_leaf), &span, as_obj(bf), 0);
            expect(g_hier_i4 == std::vector<std::pair<std::string, int32_t>>{{"NLeaf", 12}, {"NMid", 12}, {"NRoot", 12}},
                   "SendMessageUpwards coerces float 12.75f -> int32 12 for every ancestor");

            fv = -8.9f;
            g_hier_i4.clear();
            if (broadcast) broadcast(reinterpret_cast<intptr_t>(n_root), &span, as_obj(bf), 0);
            expect(g_hier_i4 == std::vector<std::pair<std::string, int32_t>>{{"NRoot", -8}, {"NMid", -8}, {"NLeaf", -8}},
                   "BroadcastMessage coerces float -8.9f -> int32 -8 for every descendant");
        }

        // 7. IEnumerator coroutine receiver with coerced float -> int (SendMessage & StartCoroutine(string, object)).
        {
            float fv = 27.0f;
            NObject bf = box_f32(fv);
            g_coro_movenext_count = 0;
            g_coro_received_i4 = -1;
            expect(player::send_message(n_root, "CoroI4", as_obj(bf), 1) && g_coro_movenext_count == 1 &&
                       g_coro_received_i4 == 27,
                   "SendMessage to IEnumerator(int) with boxed float 27.0f coerces to 27 and starts coroutine");

            fv = -6.4f;
            g_coro_movenext_count = 0;
            g_coro_received_i4 = -1;
            player::start_coroutine_by_name(n_root_mb, "CoroI4", as_obj(bf));
            expect(g_coro_movenext_count == 1 && g_coro_received_i4 == -6,
                   "StartCoroutine(string, object) coerces float -6.4f -> int32 -6");

            NObject bstr{nullptr, &cls_string, 0, nullptr, 0};
            g_coro_movenext_count = 0;
            expect(player::start_coroutine_by_name(n_root_mb, "CoroI4", as_obj(bstr)) == nullptr &&
                       g_coro_movenext_count == 0,
                   "StartCoroutine(string, object) rejects incompatible string -> int32");
        }
    }

    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}

// Headless unit tests for Unity 6 & Unity 2020 Playables / Timeline / AudioTrack icalls:
// - PlayableHandle and PlayableOutputHandle non-_Injected (Unity 6) and _Injected (Unity 2020) overloads;
// - PlayableHandle::GetPreviousTime / SetDone / IsDone, port reverse-lookup (GetOutputHandle /
//   GetInputPortFromOutputIndex / GetOutputPortFromInputIndex), and propagation;
// - PlayableGraph::Create / Destroy / GetResolver / SetResolver / MatchFrameRate / GetOutputInternal /
//   CreateScriptOutputInternal (ManagedSpanWrapper&) / Disconnect / DestroyPlayable / DestroySubgraph /
//   DestroyOutput / PlayOnFrame;
// - Animation*Playable* Unity 6 IntPtr & ManagedSpanWrapper overloads;
// - AudioClipPlayable / AudioMixerPlayable / AudioPlayableOutput / AudioPlayableGraphExtensions icalls,
//   delays, looping, volume/pan/spatialBlend, and PlayableDirector evaluation.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "animation/objects.h"
#include "assets/asset_objects.h"
#include "audio/audio.h"
#include "core/object.h"
#include "player/director.h"
#include "player/player.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"
#include "test_assert.h"

namespace {

using namespace radical;
using managed::ManagedSpanWrapper;
using radical::test::expect;
using radical::test::expect_near;

struct Handle {
    intptr_t handle = 0;
    uint32_t version = 0;
    bool operator==(const Handle& o) const { return handle == o.handle && version == o.version; }
};

struct FrameRate {
    int32_t rate = 0;
};

template <class F>
F icall(const char* name) {
    void* fn = icalls::registered_for_test(name);
    if (!fn) {
        std::printf("FAIL: missing icall %s\n", name);
        radical::test::g_failures++;
    }
    return reinterpret_cast<F>(fn);
}

struct FakeMethod {
    const char* name;
    Il2CppClass* klass;
};

struct FakeClass {
    const char* ns;
    const char* name;
    std::vector<FakeMethod> methods;
    int32_t type_token = 0;
};

struct FakeObject {
    Object* cached_ptr = nullptr;
    FakeClass* klass = nullptr;
    int32_t notify_calls = 0;
};

struct FakeTypeObj {
    FakeClass* klass = nullptr;
};

PlayableDirector* new_director(double duration) {
    auto* go = new GameObject();
    go->add_component(new Transform());
    auto* pd = new PlayableDirector();
    go->add_component(pd);
    pd->tracks_parsed = true;
    pd->duration = duration;
    return pd;
}

ManagedSpanWrapper make_span(std::u16string& storage, const char* ascii) {
    storage.clear();
    for (const char* p = ascii; *p; ++p) storage.push_back(char16_t(uint8_t(*p)));
    return ManagedSpanWrapper{storage.empty() ? nullptr : storage.data(), int32_t(storage.size())};
}

}  // namespace

int main() {
    // Minimal fake IL2CPP table for managed wrappers, Type objects, and INotificationReceiver.OnNotify.
    static FakeClass cls_director{"UnityEngine.Playables", "PlayableDirector", {}, 1};
    static FakeClass cls_object{"UnityEngine", "Object", {}, 2};
    static FakeClass cls_script{"Game", "CustomPlayableBehaviour", {}, 3};
    static FakeClass cls_receiver{"Game", "TestReceiver", {{"OnNotify", nullptr}}, 4};
    cls_receiver.methods[0].klass = reinterpret_cast<Il2CppClass*>(&cls_receiver);
    static FakeClass cls_resolver{"Game", "CustomResolver", {}, 5};
    static FakeTypeObj type_script{&cls_script};
    static FakeTypeObj type_director{&cls_director};

    il2cpp::il2cpp_class_get_name = [](Il2CppClass* k) -> const char* {
        return k ? reinterpret_cast<FakeClass*>(k)->name : "";
    };
    il2cpp::il2cpp_class_get_namespace = [](Il2CppClass* k) -> const char* {
        return k ? reinterpret_cast<FakeClass*>(k)->ns : "";
    };
    il2cpp::il2cpp_class_get_parent = [](Il2CppClass*) -> Il2CppClass* { return nullptr; };
    il2cpp::il2cpp_class_get_declaring_type = [](Il2CppClass*) -> Il2CppClass* { return nullptr; };
    il2cpp::il2cpp_class_get_method_from_name = [](Il2CppClass* k, const char* name, int argc) -> const MethodInfo* {
        if (!k || !name) return nullptr;
        auto* fc = reinterpret_cast<FakeClass*>(k);
        for (auto& m : fc->methods)
            if (std::strcmp(m.name, name) == 0 && argc == 3) return reinterpret_cast<const MethodInfo*>(&m);
        return nullptr;
    };
    il2cpp::il2cpp_method_get_name = [](const MethodInfo* m) -> const char* {
        return m ? reinterpret_cast<const FakeMethod*>(m)->name : "";
    };
    il2cpp::il2cpp_method_get_param_count = [](const MethodInfo*) -> uint32_t { return 3; };
    il2cpp::il2cpp_method_is_instance = [](const MethodInfo*) -> bool { return true; };
    il2cpp::il2cpp_method_get_class = [](const MethodInfo* m) -> Il2CppClass* {
        return m ? reinterpret_cast<const FakeMethod*>(m)->klass : nullptr;
    };
    il2cpp::il2cpp_class_get_type = [](Il2CppClass* k) -> const Il2CppType* {
        return reinterpret_cast<const Il2CppType*>(k);
    };
    il2cpp::il2cpp_type_get_object = [](const Il2CppType* t) -> Il2CppObject* {
        auto* fc = reinterpret_cast<const FakeClass*>(t);
        if (fc == &cls_script) return reinterpret_cast<Il2CppObject*>(&type_script);
        if (fc == &cls_director) return reinterpret_cast<Il2CppObject*>(&type_director);
        return nullptr;
    };
    il2cpp::il2cpp_object_get_class = [](Il2CppObject* o) -> Il2CppClass* {
        return o ? reinterpret_cast<Il2CppClass*>(reinterpret_cast<FakeObject*>(o)->klass) : nullptr;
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
    il2cpp::il2cpp_runtime_invoke = [](const MethodInfo*, void* obj, void**, Il2CppException** exc) -> Il2CppObject* {
        if (exc) *exc = nullptr;
        if (auto* fo = static_cast<FakeObject*>(obj)) fo->notify_calls++;
        return nullptr;
    };

    // 1. PlayableHandle Unity 6 (non-_Injected) and Unity 2020 (_Injected) overloads + GetPreviousTime/SetDone.
    {
        auto get_graph = icall<void (*)(intptr_t, Handle*)>(
            "UnityEngine.Playables.PlayableDirector::GetGraphHandle_Injected(System.IntPtr,UnityEngine.Playables.PlayableGraph&)");
        auto graph_root = icall<void (*)(Handle*, int32_t, Handle*)>(
            "UnityEngine.Playables.PlayableGraph::GetRootPlayableInternal_Injected(UnityEngine.Playables.PlayableGraph&,System.Int32,UnityEngine.Playables.PlayableHandle&)");
        auto graph_eval = icall<void (*)(Handle*, float)>("UnityEngine.Playables.PlayableGraph::Evaluate(System.Single)");
        auto create_handle = icall<void (*)(Handle*, Handle*)>(
            "UnityEngine.Playables.PlayableGraph::CreatePlayableHandle_Injected(UnityEngine.Playables.PlayableGraph&,UnityEngine.Playables.PlayableHandle&)");
        auto connect = icall<bool (*)(Handle*, Handle*, int32_t, Handle*, int32_t)>(
            "UnityEngine.Playables.PlayableGraph::ConnectInternal_Injected(UnityEngine.Playables.PlayableGraph&,UnityEngine.Playables.PlayableHandle&,System.Int32,UnityEngine.Playables.PlayableHandle&,System.Int32)");
        auto disconnect = icall<void (*)(Handle*, Handle*, int32_t)>(
            "UnityEngine.Playables.PlayableGraph::DisconnectInternal_Injected(UnityEngine.Playables.PlayableGraph&,UnityEngine.Playables.PlayableHandle&,System.Int32)");

        auto get_type = icall<Il2CppObject* (*)(Handle*)>("UnityEngine.Playables.PlayableHandle::GetPlayableType()");
        auto get_type_inj = icall<Il2CppObject* (*)(Handle*)>(
            "UnityEngine.Playables.PlayableHandle::GetPlayableType_Injected(UnityEngine.Playables.PlayableHandle&)");
        auto set_script = icall<void (*)(Handle*, Il2CppObject*)>(
            "UnityEngine.Playables.PlayableHandle::SetScriptInstance(System.Object)");
        auto get_script = icall<Il2CppObject* (*)(Handle*)>("UnityEngine.Playables.PlayableHandle::GetScriptInstance()");
        auto get_script_inj = icall<Il2CppObject* (*)(Handle*)>(
            "UnityEngine.Playables.PlayableHandle::GetScriptInstance_Injected(UnityEngine.Playables.PlayableHandle&)");
        auto set_dur = icall<void (*)(Handle*, double)>("UnityEngine.Playables.PlayableHandle::SetDuration(System.Double)");
        auto get_dur = icall<double (*)(Handle*)>("UnityEngine.Playables.PlayableHandle::GetDuration()");
        auto set_in_cnt = icall<void (*)(Handle*, int32_t)>("UnityEngine.Playables.PlayableHandle::SetInputCount(System.Int32)");
        auto get_in_cnt = icall<int32_t (*)(Handle*)>("UnityEngine.Playables.PlayableHandle::GetInputCount()");
        auto set_in_w = icall<void (*)(Handle*, int32_t, float)>(
            "UnityEngine.Playables.PlayableHandle::SetInputWeightFromIndex(System.Int32,System.Single)");
        auto get_in_w = icall<float (*)(Handle*, int32_t)>(
            "UnityEngine.Playables.PlayableHandle::GetInputWeightFromIndex(System.Int32)");
        auto get_in_w_inj = icall<float (*)(Handle*, int32_t)>(
            "UnityEngine.Playables.PlayableHandle::GetInputWeightFromIndex_Injected(UnityEngine.Playables.PlayableHandle&,System.Int32)");
        auto set_prop = icall<void (*)(Handle*, bool)>(
            "UnityEngine.Playables.PlayableHandle::SetPropagateSetTime(System.Boolean)");
        auto get_prop = icall<bool (*)(Handle*)>("UnityEngine.Playables.PlayableHandle::GetPropagateSetTime()");
        auto set_wrap = icall<void (*)(Handle*, int32_t)>(
            "UnityEngine.Playables.PlayableHandle::SetTimeWrapMode(UnityEngine.Playables.DirectorWrapMode)");
        auto get_wrap = icall<int32_t (*)(Handle*)>("UnityEngine.Playables.PlayableHandle::GetTimeWrapMode()");
        auto set_trav = icall<void (*)(Handle*, int32_t)>(
            "UnityEngine.Playables.PlayableHandle::SetTraversalMode(UnityEngine.Playables.PlayableTraversalMode)");
        auto get_trav = icall<int32_t (*)(Handle*)>("UnityEngine.Playables.PlayableHandle::GetTraversalMode()");
        auto set_time = icall<void (*)(Handle*, double)>("UnityEngine.Playables.PlayableHandle::SetTime(System.Double)");
        auto get_time = icall<double (*)(Handle*)>("UnityEngine.Playables.PlayableHandle::GetTime()");
        auto get_prev = icall<double (*)(Handle*)>("UnityEngine.Playables.PlayableHandle::GetPreviousTime()");
        auto get_prev_inj = icall<double (*)(Handle*)>(
            "UnityEngine.Playables.PlayableHandle::GetPreviousTime_Injected(UnityEngine.Playables.PlayableHandle&)");
        auto set_done = icall<void (*)(Handle*, bool)>("UnityEngine.Playables.PlayableHandle::SetDone(System.Boolean)");
        auto set_done_inj = icall<void (*)(Handle*, bool)>(
            "UnityEngine.Playables.PlayableHandle::SetDone_Injected(UnityEngine.Playables.PlayableHandle&,System.Boolean)");
        auto is_done = icall<bool (*)(Handle*)>("UnityEngine.Playables.PlayableHandle::IsDone()");
        auto is_done_inj = icall<bool (*)(Handle*)>(
            "UnityEngine.Playables.PlayableHandle::IsDone_Injected(UnityEngine.Playables.PlayableHandle&)");
        auto get_out_handle = icall<void (*)(Handle*, int32_t, Handle*)>(
            "UnityEngine.Playables.PlayableHandle::GetOutputHandle_Injected(UnityEngine.Playables.PlayableHandle&,System.Int32,UnityEngine.Playables.PlayableHandle&)");
        auto get_in_port_from_out = icall<int32_t (*)(Handle*, int32_t)>(
            "UnityEngine.Playables.PlayableHandle::GetInputPortFromOutputIndex(System.Int32)");
        auto get_out_port_from_in = icall<int32_t (*)(Handle*, int32_t)>(
            "UnityEngine.Playables.PlayableHandle::GetOutputPortFromInputIndex(System.Int32)");
        if (radical::test::g_failures) return 1;

        auto* pd = new_director(4.0);
        pd->update_mode = 3;  // Manual
        pd->wrap_mode = 0;    // Hold
        player::director_play(pd);
        Handle g{}, root{}, parent{}, child{};
        get_graph(reinterpret_cast<intptr_t>(pd), &g);
        graph_root(&g, 0, &root);
        create_handle(&g, &parent);
        create_handle(&g, &child);

        FakeObject script_inst{nullptr, &cls_script, 0};
        set_script(&parent, reinterpret_cast<Il2CppObject*>(&script_inst));
        expect(get_script(&parent) == reinterpret_cast<Il2CppObject*>(&script_inst) &&
                   get_script_inj(&parent) == reinterpret_cast<Il2CppObject*>(&script_inst),
               "PlayableHandle SetScriptInstance/GetScriptInstance match across Unity 6 & _Injected");
        expect(get_type(&parent) == reinterpret_cast<Il2CppObject*>(&type_script) &&
                   get_type_inj(&parent) == reinterpret_cast<Il2CppObject*>(&type_script),
               "PlayableHandle GetPlayableType matches across Unity 6 & _Injected");

        set_dur(&parent, 5.5);
        expect_near(get_dur(&parent), 5.5, 1e-9, "PlayableHandle SetDuration (Unity 6) updates duration");
        set_in_cnt(&parent, 2);
        expect(get_in_cnt(&parent) == 2, "PlayableHandle SetInputCount (Unity 6) resizes inputs");
        expect(connect(&g, &child, 0, &parent, 1), "PlayableGraph ConnectInternal connects child:0 -> parent:1");

        Handle out_dst{};
        get_out_handle(&child, 0, &out_dst);
        expect(out_dst == parent && get_in_port_from_out(&child, 0) == 1 && get_out_port_from_in(&parent, 1) == 0,
               "PlayableHandle GetOutputHandle / GetInputPortFromOutputIndex / GetOutputPortFromInputIndex round-trip");

        set_in_w(&parent, 1, 0.35f);
        expect_near(get_in_w(&parent, 1), 0.35f, 1e-6, "PlayableHandle Set/GetInputWeightFromIndex (Unity 6)");
        expect_near(get_in_w_inj(&parent, 1), 0.35f, 1e-6, "PlayableHandle GetInputWeightFromIndex_Injected parity");

        set_wrap(&parent, 1);
        expect(get_wrap(&parent) == 1, "PlayableHandle SetTimeWrapMode (Unity 6)");
        set_trav(&parent, 1);
        expect(get_trav(&parent) == 1, "PlayableHandle SetTraversalMode (Unity 6)");

        // SetPropagateSetTime: true propagates to child, false does not.
        set_prop(&parent, true);
        expect(get_prop(&parent), "PlayableHandle GetPropagateSetTime true");
        set_time(&parent, 1.25);
        expect_near(get_time(&child), 1.25, 1e-9, "SetTime propagates when propagateSetTime is true");
        expect_near(get_prev(&parent), 0.0, 1e-9, "PlayableHandle GetPreviousTime tracks prior time after SetTime");
        set_prop(&parent, false);
        set_time(&parent, 2.5);
        expect_near(get_prev(&parent), 1.25, 1e-9, "PlayableHandle GetPreviousTime updates on second SetTime");
        expect_near(get_prev_inj(&parent), 1.25, 1e-9, "PlayableHandle GetPreviousTime_Injected parity");
        expect_near(get_time(&child), 1.25, 1e-9, "SetTime does not propagate when propagateSetTime is false");

        // SetDone / IsDone on node and director root.
        set_done(&child, true);
        expect(is_done(&child) && is_done_inj(&child), "PlayableHandle SetDone(true) marks node done");
        set_done_inj(&child, false);
        expect(!is_done(&child), "PlayableHandle SetDone_Injected(false) clears node done");

        // Director root GetPreviousTime across Evaluate(dt) and SetDone override.
        graph_eval(&g, 0.75f);
        expect_near(get_time(&root), 0.75, 1e-9, "root time after Evaluate(0.75)");
        expect_near(get_prev(&root), 0.0, 1e-9, "root GetPreviousTime after first Evaluate(0.75)");
        graph_eval(&g, 0.5f);
        expect_near(get_time(&root), 1.25, 1e-9, "root time after Evaluate(0.5)");
        expect_near(get_prev(&root), 0.75, 1e-9, "root GetPreviousTime after second Evaluate(0.5)");
        set_done(&root, true);
        expect(is_done(&root), "PlayableHandle SetDone(true) on director root reports done");
        set_done(&root, false);
        expect(!is_done(&root), "PlayableHandle SetDone(false) on director root clears done");

        disconnect(&g, &parent, 1);
        get_out_handle(&child, 0, &out_dst);
        expect(out_dst.handle == 0 && get_in_port_from_out(&child, 0) == -1 && get_out_port_from_in(&parent, 1) == -1,
               "PlayableGraph DisconnectInternal clears both input and reverse output links");

        player::director_stop(pd);
    }

    // 2. PlayableGraph GetResolver, MatchFrameRate, CreateScriptOutputInternal (ManagedSpanWrapper),
    //    GetOutputInternal, PlayableOutputHandle Unity 6 overloads & notifications.
    {
        auto get_graph = icall<void (*)(intptr_t, Handle*)>(
            "UnityEngine.Playables.PlayableDirector::GetGraphHandle_Injected(System.IntPtr,UnityEngine.Playables.PlayableGraph&)");
        auto play_on_frame = icall<void (*)(intptr_t, FrameRate*)>(
            "UnityEngine.Playables.PlayableDirector::PlayOnFrame_Injected(System.IntPtr,UnityEngine.Playables.FrameRate&)");
        auto get_resolver = icall<Il2CppObject* (*)(Handle*)>("UnityEngine.Playables.PlayableGraph::GetResolver()");
        auto get_resolver_inj = icall<Il2CppObject* (*)(Handle*)>(
            "UnityEngine.Playables.PlayableGraph::GetResolver_Injected(UnityEngine.Playables.PlayableGraph&)");
        auto set_resolver = icall<void (*)(Handle*, Il2CppObject*)>(
            "UnityEngine.Playables.PlayableGraph::SetResolver(UnityEngine.IExposedPropertyTable)");
        auto is_match_fps = icall<bool (*)(Handle*)>("UnityEngine.Playables.PlayableGraph::IsMatchFrameRateEnabled()");
        auto is_match_fps_inj = icall<bool (*)(Handle*)>(
            "UnityEngine.Playables.PlayableGraph::IsMatchFrameRateEnabled_Injected(UnityEngine.Playables.PlayableGraph&)");
        auto enable_match_fps = icall<void (*)(Handle*, FrameRate*)>(
            "UnityEngine.Playables.PlayableGraph::EnableMatchFrameRate_Injected(UnityEngine.Playables.PlayableGraph&,UnityEngine.Playables.FrameRate&)");
        auto disable_match_fps =
            icall<void (*)(Handle*)>("UnityEngine.Playables.PlayableGraph::DisableMatchFrameRate()");
        auto get_fps = icall<void (*)(Handle*, FrameRate*)>(
            "UnityEngine.Playables.PlayableGraph::GetFrameRate_Injected(UnityEngine.Playables.PlayableGraph&,UnityEngine.Playables.FrameRate&)");
        auto create_script_out_span = icall<bool (*)(Handle*, ManagedSpanWrapper*, Handle*)>(
            "UnityEngine.Playables.PlayableGraph::CreateScriptOutputInternal_Injected(UnityEngine.Playables.PlayableGraph&,UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Playables.PlayableOutputHandle&)");
        auto get_output = icall<bool (*)(Handle*, int32_t, Handle*)>(
            "UnityEngine.Playables.PlayableGraph::GetOutputInternal(System.Int32,UnityEngine.Playables.PlayableOutputHandle&)");
        auto destroy_output = icall<void (*)(Handle*, Handle*)>(
            "UnityEngine.Playables.PlayableGraph::DestroyOutputInternal_Injected(UnityEngine.Playables.PlayableGraph&,UnityEngine.Playables.PlayableOutputHandle&)");

        auto out_valid = icall<bool (*)(Handle*)>("UnityEngine.Playables.PlayableOutputHandle::IsValid()");
        auto out_valid_inj = icall<bool (*)(Handle*)>(
            "UnityEngine.Playables.PlayableOutputHandle::IsValid_Injected(UnityEngine.Playables.PlayableOutputHandle&)");
        auto out_port = icall<int32_t (*)(Handle*)>("UnityEngine.Playables.PlayableOutputHandle::GetSourceOutputPort()");
        auto out_set_src = icall<void (*)(Handle*, Handle*, int32_t)>(
            "UnityEngine.Playables.PlayableOutputHandle::SetSourcePlayable_Injected(UnityEngine.Playables.PlayableOutputHandle&,UnityEngine.Playables.PlayableHandle&,System.Int32)");
        auto out_set_weight =
            icall<void (*)(Handle*, float)>("UnityEngine.Playables.PlayableOutputHandle::SetWeight(System.Single)");
        auto out_get_weight = icall<float (*)(Handle*)>("UnityEngine.Playables.PlayableOutputHandle::GetWeight()");
        auto out_set_ref_ptr = icall<void (*)(Handle*, intptr_t)>(
            "UnityEngine.Playables.PlayableOutputHandle::SetReferenceObject_Injected(UnityEngine.Playables.PlayableOutputHandle&,System.IntPtr)");
        auto out_get_ref_inj = icall<intptr_t (*)(Handle*)>(
            "UnityEngine.Playables.PlayableOutputHandle::GetReferenceObject_Injected(UnityEngine.Playables.PlayableOutputHandle&)");
        auto out_set_user = icall<void (*)(Handle*, Il2CppObject*)>(
            "UnityEngine.Playables.PlayableOutputHandle::SetUserData(UnityEngine.Object)");
        auto out_get_user_inj = icall<intptr_t (*)(Handle*)>(
            "UnityEngine.Playables.PlayableOutputHandle::GetUserData_Injected(UnityEngine.Playables.PlayableOutputHandle&)");
        auto out_add_recv = icall<void (*)(Handle*, Il2CppObject*)>(
            "UnityEngine.Playables.PlayableOutputHandle::AddNotificationReceiver(UnityEngine.Playables.INotificationReceiver)");
        auto out_push = icall<void (*)(Handle*, Handle*, Il2CppObject*, Il2CppObject*)>(
            "UnityEngine.Playables.PlayableOutputHandle::PushNotification_Injected(UnityEngine.Playables.PlayableOutputHandle&,UnityEngine.Playables.PlayableHandle&,UnityEngine.Playables.INotification,System.Object)");

        auto* pd = new_director(2.0);
        FakeObject dir_wrapper{pd, &cls_director, 0};
        managed::bind_wrapper(pd, reinterpret_cast<Il2CppObject*>(&dir_wrapper));

        FrameRate fps60{60};
        play_on_frame(reinterpret_cast<intptr_t>(pd), &fps60);
        Handle g{};
        get_graph(reinterpret_cast<intptr_t>(pd), &g);
        expect(is_match_fps(&g) && is_match_fps_inj(&g), "PlayOnFrame enables match frame rate on graph");
        FrameRate read_fps{0};
        get_fps(&g, &read_fps);
        expect(read_fps.rate == 60, "GetFrameRate returns 60 after PlayOnFrame(60)");
        disable_match_fps(&g);
        expect(!is_match_fps(&g), "DisableMatchFrameRate turns off match frame rate");
        FrameRate fps30{30};
        enable_match_fps(&g, &fps30);
        get_fps(&g, &read_fps);
        expect(is_match_fps(&g) && read_fps.rate == 30, "EnableMatchFrameRate updates frame rate to 30");

        expect(get_resolver(&g) == reinterpret_cast<Il2CppObject*>(&dir_wrapper) &&
                   get_resolver_inj(&g) == reinterpret_cast<Il2CppObject*>(&dir_wrapper),
               "PlayableGraph GetResolver defaults to owning PlayableDirector wrapper");
        FakeObject custom_res{nullptr, &cls_resolver, 0};
        set_resolver(&g, reinterpret_cast<Il2CppObject*>(&custom_res));
        expect(get_resolver(&g) == reinterpret_cast<Il2CppObject*>(&custom_res),
               "PlayableGraph SetResolver overrides GetResolver");

        std::u16string name_buf;
        ManagedSpanWrapper out_name = make_span(name_buf, "ScriptOut");
        Handle out{}, fetched{};
        expect(create_script_out_span(&g, &out_name, &out) && out_valid(&out) && out_valid_inj(&out),
               "CreateScriptOutputInternal_Injected (ManagedSpanWrapper) creates valid output");
        expect(get_output(&g, 0, &fetched) && fetched == out, "PlayableGraph GetOutputInternal(0) returns output");

        Handle dummy_src{0, 0};
        out_set_src(&out, &dummy_src, 3);
        expect(out_port(&out) == 3, "PlayableOutputHandle GetSourceOutputPort (Unity 6)");
        out_set_weight(&out, 0.75f);
        expect_near(out_get_weight(&out), 0.75f, 1e-6, "PlayableOutputHandle SetWeight/GetWeight (Unity 6)");

        auto* ref_obj = new GameObject();
        FakeObject ref_wrap{ref_obj, &cls_object, 0};
        managed::bind_wrapper(ref_obj, reinterpret_cast<Il2CppObject*>(&ref_wrap));
        out_set_ref_ptr(&out, reinterpret_cast<intptr_t>(ref_obj));
        expect(out_get_ref_inj(&out) == reinterpret_cast<intptr_t>(&ref_wrap),
               "PlayableOutputHandle Set/GetReferenceObject_Injected (IntPtr) round-trip");

        auto* user_obj = new GameObject();
        FakeObject user_wrap{user_obj, &cls_object, 0};
        managed::bind_wrapper(user_obj, reinterpret_cast<Il2CppObject*>(&user_wrap));
        out_set_user(&out, reinterpret_cast<Il2CppObject*>(&user_wrap));
        expect(out_get_user_inj(&out) == reinterpret_cast<intptr_t>(&user_wrap),
               "PlayableOutputHandle SetUserData (Unity 6) + GetUserData_Injected round-trip");

        FakeObject recv{nullptr, &cls_receiver, 0};
        FakeObject notif{nullptr, &cls_object, 0};
        out_add_recv(&out, reinterpret_cast<Il2CppObject*>(&recv));
        out_push(&out, &dummy_src, reinterpret_cast<Il2CppObject*>(&notif), nullptr);
        expect(recv.notify_calls == 1, "PlayableOutputHandle AddNotificationReceiver (Unity 6) receives PushNotification");

        destroy_output(&g, &out);
        expect(!out_valid(&out), "DestroyOutputInternal_Injected invalidates output handle");
        player::director_stop(pd);
    }

    // 3. Animation*Playable* Unity 6 IntPtr / ManagedSpanWrapper overloads.
    {
        auto create_graph = icall<void (*)(ManagedSpanWrapper*, Handle*)>(
            "UnityEngine.Playables.PlayableGraph::Create_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Playables.PlayableGraph&)");
        auto destroy_graph = icall<void (*)(Handle*)>("UnityEngine.Playables.PlayableGraph::Destroy()");
        auto graph_valid = icall<bool (*)(Handle*)>("UnityEngine.Playables.PlayableGraph::IsValid()");
        auto anim_clip_create = icall<bool (*)(Handle*, intptr_t, Handle*)>(
            "UnityEngine.Animations.AnimationClipPlayable::CreateHandleInternal_Injected(UnityEngine.Playables.PlayableGraph&,System.IntPtr,UnityEngine.Playables.PlayableHandle&)");
        auto anim_clip_get = icall<intptr_t (*)(Handle*)>(
            "UnityEngine.Animations.AnimationClipPlayable::GetAnimationClipInternal_Injected(UnityEngine.Playables.PlayableHandle&)");
        auto layer_mixer_create = icall<bool (*)(Handle*, Handle*)>(
            "UnityEngine.Animations.AnimationLayerMixerPlayable::CreateHandleInternal_Injected(UnityEngine.Playables.PlayableGraph&,UnityEngine.Playables.PlayableHandle&)");
        auto layer_set_mask = icall<void (*)(Handle*, uint32_t, intptr_t)>(
            "UnityEngine.Animations.AnimationLayerMixerPlayable::SetLayerMaskFromAvatarMaskInternal_Injected(UnityEngine.Playables.PlayableHandle&,System.UInt32,System.IntPtr)");
        auto layer_set_opt = icall<void (*)(Handle*, bool)>(
            "UnityEngine.Animations.AnimationLayerMixerPlayable::SetSingleLayerOptimizationInternal(UnityEngine.Playables.PlayableHandle&,System.Boolean)");
        auto set_anim_props = icall<void (*)(Handle*, intptr_t)>(
            "UnityEngine.Animations.AnimationPlayableExtensions::SetAnimatedPropertiesInternal_Injected(UnityEngine.Playables.PlayableHandle&,System.IntPtr)");
        auto anim_out_create = icall<bool (*)(Handle*, ManagedSpanWrapper*, Handle*)>(
            "UnityEngine.Animations.AnimationPlayableGraphExtensions::InternalCreateAnimationOutput_Injected(UnityEngine.Playables.PlayableGraph&,UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Playables.PlayableOutputHandle&)");
        auto anim_out_set_target = icall<void (*)(Handle*, intptr_t)>(
            "UnityEngine.Animations.AnimationPlayableOutput::InternalSetTarget_Injected(UnityEngine.Playables.PlayableOutputHandle&,System.IntPtr)");
        auto anim_out_get_target = icall<intptr_t (*)(Handle*)>(
            "UnityEngine.Animations.AnimationPlayableOutput::InternalGetTarget_Injected(UnityEngine.Playables.PlayableOutputHandle&)");
        auto get_dur = icall<double (*)(Handle*)>("UnityEngine.Playables.PlayableHandle::GetDuration()");

        std::u16string gname_buf, oname_buf;
        ManagedSpanWrapper gname = make_span(gname_buf, "AnimTestGraph");
        ManagedSpanWrapper oname = make_span(oname_buf, "AnimOut");
        Handle g{}, clip_h{}, layer_h{}, anim_out{};
        create_graph(&gname, &g);
        expect(graph_valid(&g), "PlayableGraph::Create_Injected creates valid standalone graph");

        auto* clip = new AnimationClip();
        clip->length = 3.25f;
        FakeObject clip_wrap{clip, &cls_object, 0};
        managed::bind_wrapper(clip, reinterpret_cast<Il2CppObject*>(&clip_wrap));

        expect(anim_clip_create(&g, reinterpret_cast<intptr_t>(clip), &clip_h) &&
                   anim_clip_get(&clip_h) == reinterpret_cast<intptr_t>(&clip_wrap),
               "AnimationClipPlayable::CreateHandleInternal_Injected (IntPtr) binds clip");
        expect_near(get_dur(&clip_h), 3.25, 1e-6, "AnimationClipPlayable initializes duration from clip length");

        expect(layer_mixer_create(&g, &layer_h), "AnimationLayerMixerPlayable creates valid handle");
        layer_set_mask(&layer_h, 0, reinterpret_cast<intptr_t>(clip));
        layer_set_opt(&layer_h, false);
        set_anim_props(&layer_h, reinterpret_cast<intptr_t>(clip));

        auto* go = new GameObject();
        auto* animator = new Animator();
        go->add_component(animator);
        FakeObject anim_wrap{animator, &cls_object, 0};
        managed::bind_wrapper(animator, reinterpret_cast<Il2CppObject*>(&anim_wrap));
        expect(anim_out_create(&g, &oname, &anim_out),
               "AnimationPlayableGraphExtensions::InternalCreateAnimationOutput_Injected (ManagedSpanWrapper)");
        anim_out_set_target(&anim_out, reinterpret_cast<intptr_t>(animator));
        expect(anim_out_get_target(&anim_out) == reinterpret_cast<intptr_t>(&anim_wrap),
               "AnimationPlayableOutput::InternalSetTarget_Injected / InternalGetTarget_Injected round-trip");

        destroy_graph(&g);
        expect(!graph_valid(&g), "PlayableGraph::Destroy invalidates standalone graph");
    }

    // 4. AudioClipPlayable, AudioMixerPlayable, AudioPlayableOutput & delays/looping evaluation.
    {
        auto create_graph = icall<void (*)(ManagedSpanWrapper*, Handle*)>(
            "UnityEngine.Playables.PlayableGraph::Create_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Playables.PlayableGraph&)");
        auto graph_play = icall<void (*)(Handle*)>("UnityEngine.Playables.PlayableGraph::Play()");
        auto graph_eval = icall<void (*)(Handle*, float)>("UnityEngine.Playables.PlayableGraph::Evaluate(System.Single)");
        auto destroy_graph = icall<void (*)(Handle*)>("UnityEngine.Playables.PlayableGraph::Destroy()");
        auto connect = icall<bool (*)(Handle*, Handle*, int32_t, Handle*, int32_t)>(
            "UnityEngine.Playables.PlayableGraph::ConnectInternal_Injected(UnityEngine.Playables.PlayableGraph&,UnityEngine.Playables.PlayableHandle&,System.Int32,UnityEngine.Playables.PlayableHandle&,System.Int32)");
        auto set_in_cnt = icall<void (*)(Handle*, int32_t)>("UnityEngine.Playables.PlayableHandle::SetInputCount(System.Int32)");
        auto get_time = icall<double (*)(Handle*)>("UnityEngine.Playables.PlayableHandle::GetTime()");
        auto get_prev = icall<double (*)(Handle*)>("UnityEngine.Playables.PlayableHandle::GetPreviousTime()");
        auto get_state = icall<int32_t (*)(Handle*)>("UnityEngine.Playables.PlayableHandle::GetPlayState()");
        auto play_h = icall<void (*)(Handle*)>("UnityEngine.Playables.PlayableHandle::Play()");

        auto create_audio_out = icall<bool (*)(Handle*, ManagedSpanWrapper*, Handle*)>(
            "UnityEngine.Audio.AudioPlayableGraphExtensions::InternalCreateAudioOutput_Injected(UnityEngine.Playables.PlayableGraph&,UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Playables.PlayableOutputHandle&)");
        auto set_audio_target = icall<void (*)(Handle*, intptr_t)>(
            "UnityEngine.Audio.AudioPlayableOutput::InternalSetTarget_Injected(UnityEngine.Playables.PlayableOutputHandle&,System.IntPtr)");
        auto get_audio_target = icall<intptr_t (*)(Handle*)>(
            "UnityEngine.Audio.AudioPlayableOutput::InternalGetTarget_Injected(UnityEngine.Playables.PlayableOutputHandle&)");
        auto set_eval_seek = icall<void (*)(Handle*, bool)>(
            "UnityEngine.Audio.AudioPlayableOutput::InternalSetEvaluateOnSeek(UnityEngine.Playables.PlayableOutputHandle&,System.Boolean)");
        auto get_eval_seek = icall<bool (*)(Handle*)>(
            "UnityEngine.Audio.AudioPlayableOutput::InternalGetEvaluateOnSeek(UnityEngine.Playables.PlayableOutputHandle&)");
        auto out_set_src = icall<void (*)(Handle*, Handle*, int32_t)>(
            "UnityEngine.Playables.PlayableOutputHandle::SetSourcePlayable_Injected(UnityEngine.Playables.PlayableOutputHandle&,UnityEngine.Playables.PlayableHandle&,System.Int32)");

        auto create_mixer = icall<bool (*)(Handle*, bool, Handle*)>(
            "UnityEngine.Audio.AudioMixerPlayable::CreateAudioMixerPlayableInternal(UnityEngine.Playables.PlayableGraph&,System.Boolean,UnityEngine.Playables.PlayableHandle&)");
        auto create_audio_clip = icall<bool (*)(Handle*, intptr_t, bool, Handle*)>(
            "UnityEngine.Audio.AudioClipPlayable::InternalCreateAudioClipPlayable_Injected(UnityEngine.Playables.PlayableGraph&,System.IntPtr,System.Boolean,UnityEngine.Playables.PlayableHandle&)");
        auto validate_audio_clip = icall<bool (*)(Handle*)>(
            "UnityEngine.Audio.AudioClipPlayable::ValidateType(UnityEngine.Playables.PlayableHandle&)");
        auto set_clip = icall<void (*)(Handle*, intptr_t)>(
            "UnityEngine.Audio.AudioClipPlayable::SetClipInternal_Injected(UnityEngine.Playables.PlayableHandle&,System.IntPtr)");
        auto get_clip = icall<intptr_t (*)(Handle*)>(
            "UnityEngine.Audio.AudioClipPlayable::GetClipInternal_Injected(UnityEngine.Playables.PlayableHandle&)");
        auto set_looped = icall<void (*)(Handle*, bool)>(
            "UnityEngine.Audio.AudioClipPlayable::SetLoopedInternal(UnityEngine.Playables.PlayableHandle&,System.Boolean)");
        auto get_looped = icall<bool (*)(Handle*)>(
            "UnityEngine.Audio.AudioClipPlayable::GetLoopedInternal(UnityEngine.Playables.PlayableHandle&)");
        auto set_vol = icall<void (*)(Handle*, float)>(
            "UnityEngine.Audio.AudioClipPlayable::SetVolumeInternal(UnityEngine.Playables.PlayableHandle&,System.Single)");
        auto get_vol = icall<float (*)(Handle*)>(
            "UnityEngine.Audio.AudioClipPlayable::GetVolumeInternal(UnityEngine.Playables.PlayableHandle&)");
        auto set_pan = icall<void (*)(Handle*, float)>(
            "UnityEngine.Audio.AudioClipPlayable::SetStereoPanInternal(UnityEngine.Playables.PlayableHandle&,System.Single)");
        auto get_pan = icall<float (*)(Handle*)>(
            "UnityEngine.Audio.AudioClipPlayable::GetStereoPanInternal(UnityEngine.Playables.PlayableHandle&)");
        auto set_spatial = icall<void (*)(Handle*, float)>(
            "UnityEngine.Audio.AudioClipPlayable::SetSpatialBlendInternal(UnityEngine.Playables.PlayableHandle&,System.Single)");
        auto get_spatial = icall<float (*)(Handle*)>(
            "UnityEngine.Audio.AudioClipPlayable::GetSpatialBlendInternal(UnityEngine.Playables.PlayableHandle&)");
        auto set_start_delay = icall<void (*)(Handle*, double)>(
            "UnityEngine.Audio.AudioClipPlayable::SetStartDelayInternal(UnityEngine.Playables.PlayableHandle&,System.Double)");
        auto get_start_delay = icall<double (*)(Handle*)>(
            "UnityEngine.Audio.AudioClipPlayable::GetStartDelayInternal(UnityEngine.Playables.PlayableHandle&)");
        auto set_pause_delay = icall<void (*)(Handle*, double)>(
            "UnityEngine.Audio.AudioClipPlayable::SetPauseDelayInternal(UnityEngine.Playables.PlayableHandle&,System.Double)");
        auto get_pause_delay = icall<double (*)(Handle*)>(
            "UnityEngine.Audio.AudioClipPlayable::GetPauseDelayInternal(UnityEngine.Playables.PlayableHandle&)");
        auto is_playing = icall<bool (*)(Handle*)>(
            "UnityEngine.Audio.AudioClipPlayable::GetIsChannelPlayingInternal(UnityEngine.Playables.PlayableHandle&)");
        auto has_looped = icall<bool (*)(Handle*)>(
            "UnityEngine.Audio.AudioClipPlayable::GetHasLoopedInternal(UnityEngine.Playables.PlayableHandle&)");

        std::u16string gname_buf, oname_buf;
        ManagedSpanWrapper gname = make_span(gname_buf, "AudioGraph");
        ManagedSpanWrapper oname = make_span(oname_buf, "AudioOut");
        Handle g{}, out{}, mixer_h{}, clip_h{};
        create_graph(&gname, &g);

        auto* go = new GameObject();
        auto* src = new audio::AudioSourceComponent();
        go->add_component(src);
        FakeObject src_wrap{src, &cls_object, 0};
        managed::bind_wrapper(src, reinterpret_cast<Il2CppObject*>(&src_wrap));

        auto* clip1 = new AudioClip();
        clip1->name = "Beep1";
        clip1->length = 1.0f;
        FakeObject clip1_wrap{clip1, &cls_object, 0};
        managed::bind_wrapper(clip1, reinterpret_cast<Il2CppObject*>(&clip1_wrap));

        auto* clip2 = new AudioClip();
        clip2->name = "Beep2";
        clip2->length = 0.5f;
        FakeObject clip2_wrap{clip2, &cls_object, 0};
        managed::bind_wrapper(clip2, reinterpret_cast<Il2CppObject*>(&clip2_wrap));

        expect(create_audio_out(&g, &oname, &out), "InternalCreateAudioOutput_Injected creates audio output");
        set_audio_target(&out, reinterpret_cast<intptr_t>(src));
        expect(get_audio_target(&out) == reinterpret_cast<intptr_t>(&src_wrap),
               "AudioPlayableOutput InternalSetTarget_Injected / InternalGetTarget_Injected round-trip");
        set_eval_seek(&out, false);
        expect(!get_eval_seek(&out), "AudioPlayableOutput Set/GetEvaluateOnSeek");

        expect(create_mixer(&g, true, &mixer_h), "AudioMixerPlayable::CreateAudioMixerPlayableInternal succeeds");
        set_in_cnt(&mixer_h, 1);
        out_set_src(&out, &mixer_h, 0);

        expect(create_audio_clip(&g, reinterpret_cast<intptr_t>(clip1), false, &clip_h),
               "AudioClipPlayable::InternalCreateAudioClipPlayable_Injected succeeds");
        expect(validate_audio_clip(&clip_h) && !validate_audio_clip(&mixer_h),
               "AudioClipPlayable::ValidateType distinguishes clip vs mixer");
        expect(get_clip(&clip_h) == reinterpret_cast<intptr_t>(&clip1_wrap), "AudioClipPlayable GetClipInternal");
        set_clip(&clip_h, reinterpret_cast<intptr_t>(clip2));
        expect(get_clip(&clip_h) == reinterpret_cast<intptr_t>(&clip2_wrap), "AudioClipPlayable SetClipInternal");
        set_looped(&clip_h, true);
        expect(get_looped(&clip_h), "AudioClipPlayable Set/GetLoopedInternal");
        set_vol(&clip_h, 0.6f);
        expect_near(get_vol(&clip_h), 0.6f, 1e-6, "AudioClipPlayable Set/GetVolumeInternal");
        set_pan(&clip_h, -0.4f);
        expect_near(get_pan(&clip_h), -0.4f, 1e-6, "AudioClipPlayable Set/GetStereoPanInternal");
        set_spatial(&clip_h, 0.8f);
        expect_near(get_spatial(&clip_h), 0.8f, 1e-6, "AudioClipPlayable Set/GetSpatialBlendInternal");
        set_start_delay(&clip_h, 0.5);
        expect_near(get_start_delay(&clip_h), 0.5, 1e-9, "AudioClipPlayable Set/GetStartDelayInternal");
        set_pause_delay(&clip_h, 1.0);
        expect_near(get_pause_delay(&clip_h), 1.0, 1e-9, "AudioClipPlayable Set/GetPauseDelayInternal");

        expect(connect(&g, &clip_h, 0, &mixer_h, 0), "connect AudioClipPlayable -> AudioMixerPlayable");
        graph_play(&g);

        // Step 0.25s: still within 0.5s startDelay, so not playing yet and time stays 0.
        graph_eval(&g, 0.25f);
        expect(!is_playing(&clip_h) && std::fabs(get_time(&clip_h)) < 1e-9 && std::fabs(get_start_delay(&clip_h) - 0.25) < 1e-9,
               "AudioClipPlayable respects startDelay before starting playback");

        // Step 0.5s: startDelay (0.25s) finishes and clip advances 0.25s -> channel plays.
        graph_eval(&g, 0.5f);
        expect(is_playing(&clip_h) && std::fabs(get_time(&clip_h) - 0.25) < 1e-9 && std::fabs(get_prev(&clip_h)) < 1e-9,
               "AudioClipPlayable starts after startDelay elapses and advances time");

        // Step 0.35s: total elapsed since play = 1.10s >= pauseDelay (1.0s), and clip time 0.25 + 0.35 = 0.60 >= 0.5s (loops!).
        graph_eval(&g, 0.35f);
        expect(has_looped(&clip_h), "AudioClipPlayable marks hasLooped after wrapping duration");
        expect(get_state(&clip_h) == 0 && !is_playing(&clip_h),
               "AudioClipPlayable pauses and stops channel when pauseDelay expires");

        // Resuming plays again.
        play_h(&clip_h);
        graph_eval(&g, 0.1f);
        expect(get_state(&clip_h) == 1 && is_playing(&clip_h), "AudioClipPlayable resumes after Play()");

        destroy_graph(&g);
    }

    // 5. PlayableDirector AudioTrack surgical rebinding and evaluation lifecycle.
    {
        auto* pd = new_director(2.0);
        pd->update_mode = 3;
        auto* track_key = new GameObject();
        auto* src1_go = new GameObject();
        auto* src1 = new audio::AudioSourceComponent();
        src1_go->add_component(src1);
        auto* src2_go = new GameObject();
        auto* src2 = new audio::AudioSourceComponent();
        src2_go->add_component(src2);
        auto* clip = new AudioClip();
        clip->name = "TimelineVoice";
        clip->length = 2.0f;

        PlayableDirector::AudioTrackState tr;
        tr.track_id = track_key->instance_id;
        tr.audio_source_id = src1->instance_id;
        tr.volume = 0.8f;
        tr.stereo_pan = -0.25f;
        tr.spatial_blend = 0.5f;
        PlayableDirector::AudioClipState c;
        c.start = 0.25;
        c.end = 1.75;
        c.clip_id = clip->instance_id;
        c.clip_volume = 0.5f;
        tr.clips.push_back(std::move(c));
        pd->audio_tracks.push_back(std::move(tr));

        player::director_play(pd);
        player::director_advance(pd, 0.5);
        expect(pd->audio_tracks[0].audio_source_id == src1->instance_id,
               "PlayableDirector AudioTrack keeps initial AudioSource binding during playback");
        player::director_set_generic_binding(pd, track_key, src2_go);
        expect(pd->audio_tracks[0].audio_source_id == src2->instance_id,
               "PlayableDirector surgical rebinding updates AudioTrack AudioSource from bound GameObject");
        player::director_pause(pd);
        player::director_resume(pd);
        player::director_stop(pd);
        expect(!pd->audio_tracks[0].clips[0].playing, "PlayableDirector Stop clears AudioTrack clip playing state");
    }

    flush_graveyard();
    return radical::test::summary("playables_bindings");
}

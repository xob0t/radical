// Headless unit tests for Unity 6 & Unity 2020 Playables / Timeline / AudioTrack icalls:
// - PlayableHandle and PlayableOutputHandle non-_Injected (Unity 6) and _Injected (Unity 2020) overloads;
// - Unity 6 (IL2CPP_TYPE_I GCHandle) vs Unity 2020 (IL2CPP_TYPE_CLASS Il2CppObject*) return-type ABI dispatch
//   on PlayableOutputHandle::GetReferenceObject_Injected and GetUserData_Injected with tagged fake GCHandles;
// - PlayableHandle::GetPreviousTime / SetDone / IsDone, port reverse-lookup (GetOutputHandle /
//   GetInputPortFromOutputIndex / GetOutputPortFromInputIndex), and propagation;
// - PlayableGraph::Create / Destroy / GetResolver / SetResolver / MatchFrameRate / GetOutputInternal /
//   CreateScriptOutputInternal (ManagedSpanWrapper&) / Disconnect / DestroyPlayable / DestroySubgraph /
//   DestroyOutput / PlayOnFrame / Stop (director and standalone) and immediate GC ref & voice cleanup;
// - Animation*Playable* Unity 6 IntPtr / ManagedSpanWrapper & Unity 2020 GetAnimationClipInternal overloads;
// - AudioClipPlayable / AudioMixerPlayable / AudioPlayableOutput / AudioPlayableGraphExtensions icalls with
//   real PCM16 FSB5 audio data on a null frame-driven mixer: delays, pauseDelay clamping, GetClipPositionSecInternal,
//   SetTime seeking, mid-playback bus routing updates, destroyed clip/source handling, and PlayableDirector AudioTrack
//   pause/play/resume/seek/loop/rebind lifecycle.
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "animation/objects.h"
#include "assets/asset_objects.h"
#include "audio/audio.h"
#include "audio/fsb5.h"
#include "core/object.h"
#include "player/director.h"
#include "player/player.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"
#include "test_assert.h"
#include "test_env.h"
#include "test_runner.h"

namespace {

namespace fs = std::filesystem;
using namespace radical;
using managed::ManagedSpanWrapper;
using radical::test::expect;
using radical::test::expect_near;

// Non-pointer tagged sentinel encoding for fake GCHandles so Unity 6 GCHandle returns can never
// accidentally equal raw Il2CppObject* wrapper pointers.
constexpr uintptr_t kFakeGCHandleXor = uintptr_t(0x5a5a5a55u);
int32_t g_live_gchandles = 0;

intptr_t fake_gchandle_for(const void* obj) {
    return obj ? intptr_t(reinterpret_cast<uintptr_t>(obj) ^ kFakeGCHandleXor) : 0;
}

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
    int argc;
    Il2CppClass* klass;
    int ret_type_enum;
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

void put32(std::vector<uint8_t>& b, uint32_t v) {
    for (int i = 0; i < 4; i++) b.push_back(uint8_t(v >> (8 * i)));
}

void put64(std::vector<uint8_t>& b, uint64_t v) {
    for (int i = 0; i < 8; i++) b.push_back(uint8_t(v >> (8 * i)));
}

void put_tag(std::vector<uint8_t>& b, const char tag[4]) {
    b.insert(b.end(), reinterpret_cast<const uint8_t*>(tag), reinterpret_cast<const uint8_t*>(tag) + 4);
}

std::vector<uint8_t> build_pcm16_fsb5(int samples_per_sound) {
    std::vector<uint8_t> data;
    const int16_t val = 12000;
    for (int s = 0; s < samples_per_sound; s++) {
        data.push_back(uint8_t(val & 0xff));
        data.push_back(uint8_t((uint16_t(val) >> 8) & 0xff));
    }
    while (data.size() % 32 != 0) data.push_back(0);

    std::vector<uint8_t> sh;
    // rate_index=9 (48000 Hz), ch_index=0 (mono), offset=0
    const uint64_t packed = (9ull << 1) | (0ull << 5) | ((uint64_t(samples_per_sound) & 0x3fffffffull) << 34);
    put64(sh, packed);

    std::vector<uint8_t> bank;
    put_tag(bank, "FSB5");
    put32(bank, 1);  // version
    put32(bank, 1);  // num_samples
    put32(bank, uint32_t(sh.size()));
    put32(bank, 0);  // name_table_size
    put32(bank, uint32_t(data.size()));
    put32(bank, uint32_t(audio::Codec::PCM16));
    bank.resize(0x3c, 0);
    bank.insert(bank.end(), sh.begin(), sh.end());
    bank.insert(bank.end(), data.begin(), data.end());
    return bank;
}

bool write_bytes(const fs::path& p, const std::vector<uint8_t>& bytes) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
    return bool(out);
}

struct TempDir {
    fs::path path;
    explicit TempDir(const char* tag) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() / ("radical_playables_" + std::string(tag) + "_" + std::to_string(stamp));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

AudioClip* make_pcm16_clip(const TempDir& dir, const char* name, int samples) {
    const std::vector<uint8_t> bank = build_pcm16_fsb5(samples);
    const fs::path file = dir.path / (std::string(name) + ".resource");
    expect(write_bytes(file, bank), "wrote PCM16 FSB5 bank for test AudioClip");
    auto* c = new AudioClip();
    c->name = name;
    c->load_type = 0;  // DecompressOnLoad
    c->channels = 1;
    c->frequency = 48000;
    c->bits_per_sample = 16;
    c->compression_format = 0;  // PCM
    c->length = float(double(samples) / 48000.0);
    c->preload_audio_data = true;
    c->load_in_background = false;
    c->resource.path = file.string();
    c->resource.offset = 0;
    c->resource.size = bank.size();
    return c;
}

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

RADICAL_TEST_MAIN(int argc, char** argv) {
    const bool flip_abi = argc > 1 && std::strcmp(argv[1], "u2020") == 0;
    // In default mode, GetReferenceObject_Injected uses Unity 6 (IL2CPP_TYPE_I -> GCHandle) while
    // GetUserData_Injected uses Unity 2020 (IL2CPP_TYPE_CLASS -> Il2CppObject* wrapper).
    // In "u2020" mode, the two are swapped so both getters are verified under both ABIs.
    const bool ref_is_direct = flip_abi;
    const bool user_is_direct = !flip_abi;

    TempDir audio_tmp(flip_abi ? "u2020" : "default");
    test::set_env("RADICAL_AUDIO", "null");
    test::set_env("RADICAL_AUDIO_CLOCK", "frames");
    test::set_env("RADICAL_AUDIO_PRELOAD", "1");
    test::set_env("RADICAL_AUDIO_ASYNC_LAZY", "0");
    audio::Mixer* mixer = audio::mixer();
    expect(mixer != nullptr && mixer->config().frame_driven, "initialized deterministic null frame-driven audio mixer");
    if (!mixer) return 1;
    // Register distinct test buses for surgical mid-playback bus routing checks.
    mixer->set_bus(2, 0, 1.0f, 1.0f);
    mixer->set_bus(4, 0, 1.0f, 1.0f);
    mixer->set_bus(5, 0, 1.0f, 1.0f);

    // Minimal fake IL2CPP table for managed wrappers, Type objects, PlayableOutputHandle return-type ABI
    // reflection, tagged GCHandles, and INotificationReceiver.OnNotify.
    static FakeClass cls_director{"UnityEngine.Playables", "PlayableDirector", {}, 1};
    static FakeClass cls_object{"UnityEngine", "Object", {}, 2};
    static FakeClass cls_script{"Game", "CustomPlayableBehaviour", {}, 3};
    static FakeClass cls_receiver{"Game", "TestReceiver", {{"OnNotify", 3, nullptr, IL2CPP_TYPE_VOID}}, 4};
    cls_receiver.methods[0].klass = reinterpret_cast<Il2CppClass*>(&cls_receiver);
    static FakeClass cls_resolver{"Game", "CustomResolver", {}, 5};
    static FakeClass cls_output_handle{
        "UnityEngine.Playables",
        "PlayableOutputHandle",
        {{"GetReferenceObject_Injected", 1, nullptr, ref_is_direct ? IL2CPP_TYPE_CLASS : IL2CPP_TYPE_I},
         {"GetUserData_Injected", 1, nullptr, user_is_direct ? IL2CPP_TYPE_CLASS : IL2CPP_TYPE_I}},
        6};
    cls_output_handle.methods[0].klass = reinterpret_cast<Il2CppClass*>(&cls_output_handle);
    cls_output_handle.methods[1].klass = reinterpret_cast<Il2CppClass*>(&cls_output_handle);
    static FakeTypeObj type_script{&cls_script};
    static FakeTypeObj type_director{&cls_director};
    static int fake_domain_tok = 0;
    static int fake_assembly_tok = 0;
    static int fake_image_tok = 0;

    il2cpp::il2cpp_domain_get = []() -> Il2CppDomain* { return reinterpret_cast<Il2CppDomain*>(&fake_domain_tok); };
    il2cpp::il2cpp_domain_get_assemblies = [](const Il2CppDomain*, size_t* n) -> const Il2CppAssembly** {
        static const Il2CppAssembly* asms[1] = {reinterpret_cast<const Il2CppAssembly*>(&fake_assembly_tok)};
        if (n) *n = 1;
        return asms;
    };
    il2cpp::il2cpp_assembly_get_image = [](const Il2CppAssembly*) -> const Il2CppImage* {
        return reinterpret_cast<const Il2CppImage*>(&fake_image_tok);
    };
    il2cpp::il2cpp_image_get_name = [](const Il2CppImage*) -> const char* { return "UnityEngine.CoreModule.dll"; };
    il2cpp::il2cpp_class_from_name = [](const Il2CppImage*, const char* ns, const char* name) -> Il2CppClass* {
        if (ns && name && std::strcmp(ns, "UnityEngine.Playables") == 0 &&
            std::strcmp(name, "PlayableOutputHandle") == 0) {
            return reinterpret_cast<Il2CppClass*>(&cls_output_handle);
        }
        return nullptr;
    };
    il2cpp::il2cpp_class_get_name = [](Il2CppClass* k) -> const char* {
        return k ? reinterpret_cast<FakeClass*>(k)->name : "";
    };
    il2cpp::il2cpp_class_get_namespace = [](Il2CppClass* k) -> const char* {
        return k ? reinterpret_cast<FakeClass*>(k)->ns : "";
    };
    il2cpp::il2cpp_class_get_parent = [](Il2CppClass*) -> Il2CppClass* { return nullptr; };
    il2cpp::il2cpp_class_get_declaring_type = [](Il2CppClass*) -> Il2CppClass* { return nullptr; };
    il2cpp::il2cpp_class_get_method_from_name = [](Il2CppClass* k, const char* name, int arg_count) -> const MethodInfo* {
        if (!k || !name) return nullptr;
        auto* fc = reinterpret_cast<FakeClass*>(k);
        for (auto& m : fc->methods) {
            if (std::strcmp(m.name, name) == 0 && m.argc == arg_count) return reinterpret_cast<const MethodInfo*>(&m);
        }
        return nullptr;
    };
    il2cpp::il2cpp_method_get_name = [](const MethodInfo* m) -> const char* {
        return m ? reinterpret_cast<const FakeMethod*>(m)->name : "";
    };
    il2cpp::il2cpp_method_get_param_count = [](const MethodInfo* m) -> uint32_t {
        return m ? uint32_t(reinterpret_cast<const FakeMethod*>(m)->argc) : 0u;
    };
    il2cpp::il2cpp_method_is_instance = [](const MethodInfo*) -> bool { return true; };
    il2cpp::il2cpp_method_get_class = [](const MethodInfo* m) -> Il2CppClass* {
        return m ? reinterpret_cast<const FakeMethod*>(m)->klass : nullptr;
    };
    il2cpp::il2cpp_method_get_return_type = [](const MethodInfo* m) -> const Il2CppType* {
        return m ? reinterpret_cast<const Il2CppType*>(&reinterpret_cast<const FakeMethod*>(m)->ret_type_enum)
                 : nullptr;
    };
    il2cpp::il2cpp_type_get_type = [](const Il2CppType* t) -> int {
        return t ? *reinterpret_cast<const int*>(t) : IL2CPP_TYPE_VOID;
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
        if (!obj) return nullptr;
        g_live_gchandles++;
        return reinterpret_cast<Il2CppGCHandle>(reinterpret_cast<uintptr_t>(obj) ^ kFakeGCHandleXor);
    };
    il2cpp::il2cpp_gchandle_get_target = [](Il2CppGCHandle h) -> Il2CppObject* {
        if (!h) return nullptr;
        return reinterpret_cast<Il2CppObject*>(reinterpret_cast<uintptr_t>(h) ^ kFakeGCHandleXor);
    };
    il2cpp::il2cpp_gchandle_free = [](Il2CppGCHandle h) {
        if (h) g_live_gchandles--;
    };
    il2cpp::il2cpp_runtime_invoke = [](const MethodInfo*, void* obj, void**, Il2CppException** exc) -> Il2CppObject* {
        if (exc) *exc = nullptr;
        if (auto* fo = static_cast<FakeObject*>(obj)) fo->notify_calls++;
        return nullptr;
    };

    // Verify unused non-_Injected GetReferenceObject() / GetUserData() and bogus GetHasLoopedInternal are removed.
    expect(icalls::registered_for_test("UnityEngine.Playables.PlayableOutputHandle::GetReferenceObject()") == nullptr,
           "unused PlayableOutputHandle::GetReferenceObject() icall removed");
    expect(icalls::registered_for_test("UnityEngine.Playables.PlayableOutputHandle::GetUserData()") == nullptr,
           "unused PlayableOutputHandle::GetUserData() icall removed");
    expect(icalls::registered_for_test(
               "UnityEngine.Audio.AudioClipPlayable::GetHasLoopedInternal(UnityEngine.Playables.PlayableHandle&)") ==
               nullptr,
           "non-existent AudioClipPlayable::GetHasLoopedInternal icall removed");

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

        const int32_t handles_before_script = g_live_gchandles;
        FakeObject script_inst{nullptr, &cls_script, 0};
        set_script(&parent, reinterpret_cast<Il2CppObject*>(&script_inst));
        expect(g_live_gchandles == handles_before_script + 1,
               "PlayableHandle SetScriptInstance roots managed script instance with a GC handle");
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
        expect(g_live_gchandles == handles_before_script,
               "PlayableDirector Stop immediately releases PlayableNode GC handles");
    }

    // 2. PlayableGraph GetResolver, MatchFrameRate, CreateScriptOutputInternal (ManagedSpanWrapper),
    //    GetOutputInternal, PlayableOutputHandle IsNull / Unity 6 vs Unity 2020 return-type ABI dispatch,
    //    notifications, and immediate GC ref release on director Stop / Destroy.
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

        auto out_is_null = icall<bool (*)(Handle*)>("UnityEngine.Playables.PlayableOutputHandle::IsNull()");
        auto out_is_null_inj = icall<bool (*)(Handle*)>(
            "UnityEngine.Playables.PlayableOutputHandle::IsNull_Injected(UnityEngine.Playables.PlayableOutputHandle&)");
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

        Handle null_out{};
        expect(out_is_null(&null_out) && out_is_null_inj(&null_out),
               "PlayableOutputHandle::IsNull / IsNull_Injected true on zero handle");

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
        const int32_t handles_before_graph_refs = g_live_gchandles;
        FakeObject custom_res{nullptr, &cls_resolver, 0};
        set_resolver(&g, reinterpret_cast<Il2CppObject*>(&custom_res));
        expect(get_resolver(&g) == reinterpret_cast<Il2CppObject*>(&custom_res),
               "PlayableGraph SetResolver overrides GetResolver");

        std::u16string name_buf;
        ManagedSpanWrapper out_name = make_span(name_buf, "ScriptOut");
        Handle out{}, fetched{};
        expect(create_script_out_span(&g, &out_name, &out) && !out_is_null(&out) && !out_is_null_inj(&out) &&
                   out_valid(&out) && out_valid_inj(&out),
               "CreateScriptOutputInternal_Injected (ManagedSpanWrapper) creates valid non-null output");
        expect(get_output(&g, 0, &fetched) && fetched == out, "PlayableGraph GetOutputInternal(0) returns output");

        Handle dummy_src{0, 0};
        out_set_src(&out, &dummy_src, 3);
        expect(out_port(&out) == 3, "PlayableOutputHandle GetSourceOutputPort (Unity 6)");
        out_set_weight(&out, 0.75f);
        expect_near(out_get_weight(&out), 0.75f, 1e-6, "PlayableOutputHandle SetWeight/GetWeight (Unity 6)");

        // Verify Unity 6 (GCHandle) vs Unity 2020 (direct Il2CppObject*) ABI dispatch with tagged sentinel handles.
        auto* ref_obj = new GameObject();
        FakeObject ref_wrap{ref_obj, &cls_object, 0};
        managed::bind_wrapper(ref_obj, reinterpret_cast<Il2CppObject*>(&ref_wrap));
        out_set_ref_ptr(&out, reinterpret_cast<intptr_t>(ref_obj));
        const int32_t handles_before_ref_get = g_live_gchandles;
        const intptr_t ref_got = out_get_ref_inj(&out);
        if (ref_is_direct) {
            expect(ref_got == reinterpret_cast<intptr_t>(&ref_wrap) && ref_got != fake_gchandle_for(&ref_wrap) &&
                       g_live_gchandles == handles_before_ref_get,
                   "PlayableOutputHandle GetReferenceObject_Injected (Unity 2020 IL2CPP_TYPE_CLASS) returns raw wrapper");
        } else {
            expect(ref_got == fake_gchandle_for(&ref_wrap) && ref_got != reinterpret_cast<intptr_t>(&ref_wrap) &&
                       g_live_gchandles == handles_before_ref_get + 1,
                   "PlayableOutputHandle GetReferenceObject_Injected (Unity 6 IL2CPP_TYPE_I) returns tagged GCHandle");
        }

        auto* user_obj = new GameObject();
        FakeObject user_wrap{user_obj, &cls_object, 0};
        managed::bind_wrapper(user_obj, reinterpret_cast<Il2CppObject*>(&user_wrap));
        out_set_user(&out, reinterpret_cast<Il2CppObject*>(&user_wrap));
        const int32_t handles_before_user_get = g_live_gchandles;
        const intptr_t user_got = out_get_user_inj(&out);
        if (user_is_direct) {
            expect(user_got == reinterpret_cast<intptr_t>(&user_wrap) && user_got != fake_gchandle_for(&user_wrap) &&
                       g_live_gchandles == handles_before_user_get,
                   "PlayableOutputHandle GetUserData_Injected (Unity 2020 IL2CPP_TYPE_CLASS) returns raw wrapper");
        } else {
            expect(user_got == fake_gchandle_for(&user_wrap) && user_got != reinterpret_cast<intptr_t>(&user_wrap) &&
                       g_live_gchandles == handles_before_user_get + 1,
                   "PlayableOutputHandle GetUserData_Injected (Unity 6 IL2CPP_TYPE_I) returns tagged GCHandle");
        }

        FakeObject recv{nullptr, &cls_receiver, 0};
        FakeObject notif{nullptr, &cls_object, 0};
        out_add_recv(&out, reinterpret_cast<Il2CppObject*>(&recv));
        out_push(&out, &dummy_src, reinterpret_cast<Il2CppObject*>(&notif), nullptr);
        expect(recv.notify_calls == 1, "PlayableOutputHandle AddNotificationReceiver (Unity 6) receives PushNotification");

        // Keep one output alive across director_stop to verify immediate cleanup of custom_resolver + receiver GC refs.
        Handle out2{};
        ManagedSpanWrapper out2_name = make_span(name_buf, "ScriptOut2");
        expect(create_script_out_span(&g, &out2_name, &out2), "create second script output on director graph");
        out_add_recv(&out2, reinterpret_cast<Il2CppObject*>(&recv));

        destroy_output(&g, &out);
        expect(!out_valid(&out), "DestroyOutputInternal_Injected invalidates output handle");

        const int32_t handles_before_stop = g_live_gchandles;
        player::director_stop(pd);
        expect(!out_valid(&out2) && g_live_gchandles == handles_before_stop - 2,
               "director_stop immediately invalidates outputs and frees resolver + receiver GC handles");
        expect(g_live_gchandles >= handles_before_graph_refs, "GC handle accounting balanced");

        // Also verify director_destroyed immediately releases graph GC refs.
        player::director_play(pd);
        get_graph(reinterpret_cast<intptr_t>(pd), &g);
        const int32_t handles_before_destroy_refs = g_live_gchandles;
        set_resolver(&g, reinterpret_cast<Il2CppObject*>(&custom_res));
        expect(create_script_out_span(&g, &out2_name, &out2), "create output before director destroy");
        out_add_recv(&out2, reinterpret_cast<Il2CppObject*>(&recv));
        expect(g_live_gchandles == handles_before_destroy_refs + 2, "two graph GC handles rooted before destroy");
        player::director_destroyed(pd);
        expect(!out_valid(&out2) && g_live_gchandles == handles_before_destroy_refs,
               "director_destroyed immediately releases graph outputs and GC handles");
    }

    // 3. Animation*Playable* Unity 6 IntPtr / ManagedSpanWrapper & Unity 2020 GetAnimationClipInternal overloads.
    {
        auto create_graph = icall<void (*)(ManagedSpanWrapper*, Handle*)>(
            "UnityEngine.Playables.PlayableGraph::Create_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Playables.PlayableGraph&)");
        auto destroy_graph = icall<void (*)(Handle*)>("UnityEngine.Playables.PlayableGraph::Destroy()");
        auto graph_valid = icall<bool (*)(Handle*)>("UnityEngine.Playables.PlayableGraph::IsValid()");
        auto anim_clip_create = icall<bool (*)(Handle*, intptr_t, Handle*)>(
            "UnityEngine.Animations.AnimationClipPlayable::CreateHandleInternal_Injected(UnityEngine.Playables.PlayableGraph&,System.IntPtr,UnityEngine.Playables.PlayableHandle&)");
        auto anim_clip_get_inj = icall<intptr_t (*)(Handle*)>(
            "UnityEngine.Animations.AnimationClipPlayable::GetAnimationClipInternal_Injected(UnityEngine.Playables.PlayableHandle&)");
        auto anim_clip_get = icall<Il2CppObject* (*)(Handle*)>(
            "UnityEngine.Animations.AnimationClipPlayable::GetAnimationClipInternal(UnityEngine.Playables.PlayableHandle&)");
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
                   anim_clip_get_inj(&clip_h) == fake_gchandle_for(&clip_wrap) &&
                   anim_clip_get(&clip_h) == reinterpret_cast<Il2CppObject*>(&clip_wrap),
               "AnimationClipPlayable GetAnimationClipInternal (Unity 2020 wrapper) & _Injected (Unity 6 GCHandle)");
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
        expect(anim_out_get_target(&anim_out) == fake_gchandle_for(&anim_wrap),
               "AnimationPlayableOutput::InternalSetTarget_Injected / InternalGetTarget_Injected tagged GCHandle");

        destroy_graph(&g);
        expect(!graph_valid(&g), "PlayableGraph::Destroy invalidates standalone graph");
    }

    // 4. AudioClipPlayable, AudioMixerPlayable, AudioPlayableOutput with REAL PCM16 FSB5 audio data:
    //    delays, pauseDelay step clamp, GetClipPositionSecInternal, SetTime seeking, bus rebinding,
    //    destroyed clip/source mid-playback, and director.Stop() / PlayableGraph.Stop() voice shutdown.
    {
        auto get_graph = icall<void (*)(intptr_t, Handle*)>(
            "UnityEngine.Playables.PlayableDirector::GetGraphHandle_Injected(System.IntPtr,UnityEngine.Playables.PlayableGraph&)");
        auto create_graph = icall<void (*)(ManagedSpanWrapper*, Handle*)>(
            "UnityEngine.Playables.PlayableGraph::Create_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Playables.PlayableGraph&)");
        auto graph_play = icall<void (*)(Handle*)>("UnityEngine.Playables.PlayableGraph::Play()");
        auto graph_stop = icall<void (*)(Handle*)>("UnityEngine.Playables.PlayableGraph::Stop()");
        auto graph_eval = icall<void (*)(Handle*, float)>("UnityEngine.Playables.PlayableGraph::Evaluate(System.Single)");
        auto destroy_graph = icall<void (*)(Handle*)>("UnityEngine.Playables.PlayableGraph::Destroy()");
        auto connect = icall<bool (*)(Handle*, Handle*, int32_t, Handle*, int32_t)>(
            "UnityEngine.Playables.PlayableGraph::ConnectInternal_Injected(UnityEngine.Playables.PlayableGraph&,UnityEngine.Playables.PlayableHandle&,System.Int32,UnityEngine.Playables.PlayableHandle&,System.Int32)");
        auto set_in_cnt = icall<void (*)(Handle*, int32_t)>("UnityEngine.Playables.PlayableHandle::SetInputCount(System.Int32)");
        auto set_time = icall<void (*)(Handle*, double)>("UnityEngine.Playables.PlayableHandle::SetTime(System.Double)");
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
        auto get_clip_pos_sec = icall<float (*)(Handle*)>(
            "UnityEngine.Audio.AudioClipPlayable::GetClipPositionSecInternal(UnityEngine.Playables.PlayableHandle&)");

        std::u16string gname_buf, oname_buf;
        ManagedSpanWrapper gname = make_span(gname_buf, "AudioGraph");
        ManagedSpanWrapper oname = make_span(oname_buf, "AudioOut");
        Handle g{}, out{}, mixer_h{}, clip_h{};
        create_graph(&gname, &g);

        auto* go = new GameObject();
        auto* src = new audio::AudioSourceComponent();
        src->source.bus_id = 2;
        src->source.bus_input_scale = 0.75f;
        go->add_component(src);
        FakeObject src_wrap{src, &cls_object, 0};
        managed::bind_wrapper(src, reinterpret_cast<Il2CppObject*>(&src_wrap));

        auto* go2 = new GameObject();
        auto* src2 = new audio::AudioSourceComponent();
        src2->source.bus_id = 4;
        src2->source.bus_input_scale = 0.5f;
        go2->add_component(src2);
        FakeObject src2_wrap{src2, &cls_object, 0};
        managed::bind_wrapper(src2, reinterpret_cast<Il2CppObject*>(&src2_wrap));

        auto* clip1 = make_pcm16_clip(audio_tmp, "Beep1", 48000);  // 1.0s
        FakeObject clip1_wrap{clip1, &cls_object, 0};
        managed::bind_wrapper(clip1, reinterpret_cast<Il2CppObject*>(&clip1_wrap));

        auto* clip2 = make_pcm16_clip(audio_tmp, "Beep2", 24000);  // 0.5s
        FakeObject clip2_wrap{clip2, &cls_object, 0};
        managed::bind_wrapper(clip2, reinterpret_cast<Il2CppObject*>(&clip2_wrap));

        expect(create_audio_out(&g, &oname, &out), "InternalCreateAudioOutput_Injected creates audio output");
        set_audio_target(&out, reinterpret_cast<intptr_t>(src));
        expect(get_audio_target(&out) == fake_gchandle_for(&src_wrap),
               "AudioPlayableOutput InternalSetTarget_Injected / InternalGetTarget_Injected tagged GCHandle");
        set_eval_seek(&out, false);
        expect(!get_eval_seek(&out), "AudioPlayableOutput Set/GetEvaluateOnSeek");

        expect(create_mixer(&g, true, &mixer_h), "AudioMixerPlayable::CreateAudioMixerPlayableInternal succeeds");
        set_in_cnt(&mixer_h, 1);
        out_set_src(&out, &mixer_h, 0);

        expect(create_audio_clip(&g, reinterpret_cast<intptr_t>(clip1), false, &clip_h),
               "AudioClipPlayable::InternalCreateAudioClipPlayable_Injected succeeds");
        expect(validate_audio_clip(&clip_h) && !validate_audio_clip(&mixer_h),
               "AudioClipPlayable::ValidateType distinguishes clip vs mixer");
        expect(get_clip(&clip_h) == fake_gchandle_for(&clip1_wrap), "AudioClipPlayable GetClipInternal");
        set_clip(&clip_h, reinterpret_cast<intptr_t>(clip2));
        expect(get_clip(&clip_h) == fake_gchandle_for(&clip2_wrap), "AudioClipPlayable SetClipInternal");
        set_looped(&clip_h, false);
        expect(!get_looped(&clip_h), "AudioClipPlayable Set/GetLoopedInternal false");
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
               "AudioClipPlayable respects startDelay before starting real mixer playback");

        // Step 0.5s: startDelay (0.25s) finishes and clip advances 0.25s -> real mixer voice plays at 0.25s.
        graph_eval(&g, 0.5f);
        expect(is_playing(&clip_h) && std::fabs(get_time(&clip_h) - 0.25) < 1e-9 && std::fabs(get_prev(&clip_h)) < 1e-9,
               "AudioClipPlayable starts real mixer voice after startDelay and advances time");
        expect_near(double(get_clip_pos_sec(&clip_h)), 0.25, 0.01,
                    "AudioClipPlayable GetClipPositionSecInternal matches live voice position");

        // Step 0.35s when remaining pauseDelay is 0.25s: step clamps to 0.25s so time lands on 0.50s (no overshoot!).
        graph_eval(&g, 0.35f);
        expect_near(get_time(&clip_h), 0.50, 1e-9,
                    "AudioClipPlayable clamps step to pauseDelay so time does not overshoot duration");
        expect(get_state(&clip_h) == 0 && !is_playing(&clip_h),
               "AudioClipPlayable pauses and stops real mixer voice when pauseDelay expires");

        // Enable looping, seek via SetTime, resume, and verify live seek + bus rebinding + destroyed clip/source.
        set_looped(&clip_h, true);
        expect(get_looped(&clip_h), "AudioClipPlayable Set/GetLoopedInternal true");
        set_time(&clip_h, 0.1);
        play_h(&clip_h);
        graph_eval(&g, 0.05f);
        expect(get_state(&clip_h) == 1 && is_playing(&clip_h),
               "AudioClipPlayable resumes real mixer voice after Play()");
        expect_near(double(get_clip_pos_sec(&clip_h)), 0.15, 0.01,
                    "AudioClipPlayable starts at SetTime + dt (0.15s)");

        // SetTime() while actively playing (small 0.08s forward jump) seeks the live voice.
        set_time(&clip_h, 0.23);
        graph_eval(&g, 0.0f);
        expect_near(double(get_clip_pos_sec(&clip_h)), 0.23, 0.01,
                    "AudioClipPlayable SetTime() while playing seeks active mixer voice");

        // Rebind AudioPlayableOutput target mid-playback to src2 on bus 4, then destroy src2 mid-playback.
        set_audio_target(&out, reinterpret_cast<intptr_t>(src2));
        graph_eval(&g, 0.02f);
        expect(is_playing(&clip_h), "AudioClipPlayable stays playing after target AudioSource rebind");
        retire_object(src2);
        graph_eval(&g, 0.02f);
        expect(is_playing(&clip_h) && get_audio_target(&out) == 0,
               "AudioClipPlayable survives destroyed AudioSource mid-playback and clears target");

        // Destroying AudioClip mid-playback immediately stops the active voice.
        retire_object(clip2);
        graph_eval(&g, 0.02f);
        expect(!is_playing(&clip_h), "AudioClipPlayable stops active voice when AudioClip is destroyed mid-playback");

        // Setting a clip with unreadable/missing clip_data must NOT fake-play (audio_voice_playing stays false).
        auto* bad_clip = new AudioClip();
        bad_clip->name = "BadBank";
        bad_clip->length = 1.0f;
        const fs::path bad_file = audio_tmp.path / "bad_bank.resource";
        write_bytes(bad_file, {0x42, 0x41, 0x44, 0x21});
        bad_clip->resource.path = bad_file.string();
        bad_clip->resource.size = 4;
        set_clip(&clip_h, reinterpret_cast<intptr_t>(bad_clip));
        set_time(&clip_h, 0.0);
        graph_eval(&g, 0.05f);
        expect(!is_playing(&clip_h), "AudioClipPlayable does not fake-play when clip_data fails to load");

        destroy_graph(&g);

        // Verify PlayableDirector.Stop() and PlayableGraph.Stop() immediately stop AudioClipPlayable voices
        // created on a PlayableDirector's graph!
        auto* dir_pd = new_director(4.0);
        dir_pd->update_mode = 3;
        player::director_play(dir_pd);
        Handle dg{}, dout{}, dclip_h{};
        get_graph(reinterpret_cast<intptr_t>(dir_pd), &dg);
        expect(create_audio_out(&dg, &oname, &dout), "create AudioPlayableOutput on PlayableDirector graph");
        expect(create_audio_clip(&dg, reinterpret_cast<intptr_t>(clip1), true, &dclip_h),
               "create AudioClipPlayable on PlayableDirector graph");
        out_set_src(&dout, &dclip_h, 0);
        graph_eval(&dg, 0.1f);
        expect(is_playing(&dclip_h), "AudioClipPlayable on PlayableDirector graph starts real mixer voice");

        // PlayableGraph.Stop() on director graph stops AudioClipPlayable voice immediately.
        graph_stop(&dg);
        expect(!is_playing(&dclip_h),
               "PlayableGraph::Stop() on director graph immediately stops AudioClipPlayable voice");

        // Resume and restart voice, then verify director_stop() stops it immediately.
        player::director_resume(dir_pd);
        graph_eval(&dg, 0.1f);
        expect(is_playing(&dclip_h), "AudioClipPlayable resumes on director graph after director_resume");
        player::director_stop(dir_pd);
        expect(!is_playing(&dclip_h),
               "PlayableDirector::Stop() immediately stops AudioClipPlayable voice and releases graph");
    }

    // 5. PlayableDirector AudioTrack real-mixer lifecycle:
    //    real voice activation, surgical bus rebinding (set_source_bus), Pause() -> Play(),
    //    paused seek outside clip + Resume() (no blip), paused seek inside clip + Resume(),
    //    SetTime() / root SetTime() small seeks & loop wrap seeking, destroyed AudioSource & AudioClip mid-playback.
    {
        auto* pd = new_director(2.0);
        pd->update_mode = 3;  // Manual
        pd->wrap_mode = 1;    // Loop
        auto* track_key = new GameObject();
        auto* src1_go = new GameObject();
        auto* src1 = new audio::AudioSourceComponent();
        src1->source.bus_id = 2;
        src1->source.bus_input_scale = 0.75f;
        src1_go->add_component(src1);
        auto* src2_go = new GameObject();
        auto* src2 = new audio::AudioSourceComponent();
        src2->source.bus_id = 5;
        src2->source.bus_input_scale = 0.5f;
        src2_go->add_component(src2);
        auto* clip = make_pcm16_clip(audio_tmp, "TimelineVoice", 96000);  // 2.0s @ 48kHz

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

        // Start playback and advance into [0.25, 1.75): real voice MUST start and be active!
        player::director_play(pd);
        player::director_advance(pd, 0.5);
        auto& clip_st = pd->audio_tracks[0].clips[0];
        expect(clip_st.playing && clip_st.voice && clip_st.voice->active && !clip_st.voice->paused,
               "PlayableDirector AudioTrack starts real active mixer voice inside clip range");
        expect(clip_st.voice->bus_id == 2 && std::fabs(clip_st.voice->bus_input_scale - 0.75f) < 1e-6f,
               "AudioTrack voice initially routed to src1 bus (2, scale 0.75)");
        expect(mixer->position(*clip_st.voice) == 12000,
               "AudioTrack voice starts at exact sample frame for local time 0.25s (12000)");

        // Steady-state advance with unchanged bus must NOT call set_source_bus spuriously.
        const uint64_t gen_steady = clip_st.voice->shared->catch_up_gen.load(std::memory_order_acquire);
        player::director_advance(pd, 0.05);
        expect(clip_st.voice->shared->catch_up_gen.load(std::memory_order_acquire) == gen_steady,
               "steady-state AudioTrack advance does not spuriously call set_source_bus");

        // Surgical rebinding to src2 (bus 5, scale 0.5) mid-playback MUST call set_source_bus!
        player::director_set_generic_binding(pd, track_key, src2_go);
        expect(pd->audio_tracks[0].audio_source_id == src2->instance_id,
               "PlayableDirector surgical rebinding updates AudioTrack AudioSource from bound GameObject");
        player::director_advance(pd, 0.05);
        expect(clip_st.voice->bus_id == 5 && std::fabs(clip_st.voice->bus_input_scale - 0.5f) < 1e-6f &&
                   clip_st.voice->shared->catch_up_gen.load(std::memory_order_acquire) > gen_steady,
               "mid-playback AudioTrack surgical rebind updates mixer bus via set_source_bus");

        // Small (< 0.25s) PlayableHandle::SetTime (director_set_root_time) seeks the active voice!
        player::director_set_root_time(pd, 0.75);  // local = 0.50s
        player::director_advance(pd, 0.05);        // cur_time = 0.80s -> local = 0.55s -> 26400 samples
        expect(clip_st.playing && clip_st.voice->active && mixer->position(*clip_st.voice) == 26400,
               "director_set_root_time() small seek repositions active AudioTrack voice via set_position");

        // Pause() -> Play() restarts cleanly: voice is active and NOT stuck paused!
        player::director_pause(pd);
        expect(clip_st.voice->paused, "director_pause pauses active AudioTrack voice");
        pd->initial_time = 0.5;
        player::director_play(pd);
        expect(clip_st.playing && clip_st.voice->active && !clip_st.voice->paused,
               "Pause() -> Play() restarts AudioTrack cleanly without leaving voice stuck paused");
        expect(mixer->position(*clip_st.voice) == 12000,
               "Pause() -> Play() starts AudioTrack voice at initial_time (local 0.25s = 12000 samples)");

        // Paused seek INSIDE clip + Resume(): seeks and unpauses cleanly.
        player::director_pause(pd);
        expect(clip_st.voice->paused, "paused before inside-clip seek");
        player::director_set_time(pd, 1.0);  // local = 0.75s -> 36000 samples
        player::director_resume(pd);
        expect(clip_st.playing && clip_st.voice->active && !clip_st.voice->paused &&
                   mixer->position(*clip_st.voice) == 36000,
               "paused seek inside clip + Resume() seeks and unpauses AudioTrack voice cleanly");

        // Paused seek OUTSIDE clip + Resume(): stops voice immediately so no audible blip occurs!
        player::director_pause(pd);
        expect(clip_st.voice->paused, "paused before outside-clip seek");
        player::director_set_time(pd, 1.9);  // outside [0.25, 1.75)
        player::director_resume(pd);
        expect(!clip_st.playing && !clip_st.voice->active,
               "paused seek outside clip + Resume() stops AudioTrack voice immediately without blip");

        // Advance back inside clip, then test destroyed AudioSource mid-playback -> fallback to master bus 0.
        player::director_set_time(pd, 0.5);
        player::director_advance(pd, 0.0);
        expect(clip_st.playing && clip_st.voice->active && clip_st.voice->bus_id == 5,
               "AudioTrack voice restarted on bus 5 before AudioSource destruction");
        const uint64_t gen_before_src_destroy = clip_st.voice->shared->catch_up_gen.load(std::memory_order_acquire);
        retire_object(src2);
        player::director_advance(pd, 0.05);
        expect(clip_st.playing && clip_st.voice->active && clip_st.voice->bus_id == 0 &&
                   std::fabs(clip_st.voice->bus_input_scale - 1.0f) < 1e-6f &&
                   clip_st.voice->shared->catch_up_gen.load(std::memory_order_acquire) > gen_before_src_destroy,
               "destroyed AudioSource mid-playback cleanly re-routes active AudioTrack voice to master bus 0");

        // Destroyed AudioClip mid-playback -> stops active voice and clears playing = false!
        retire_object(clip);
        player::director_advance(pd, 0.05);
        expect(!clip_st.playing && !clip_st.voice->active,
               "destroyed AudioClip mid-playback stops active AudioTrack voice and clears playing state");

        player::director_stop(pd);
    }

    // 6. Short-timeline (< 0.25s) backward loop wrap triggers set_position on active AudioTrack voice.
    {
        auto* pd = new_director(0.20);
        pd->update_mode = 3;  // Manual
        pd->wrap_mode = 1;    // Loop
        auto* clip = make_pcm16_clip(audio_tmp, "ShortLoopVoice", 48000);  // 1.0s

        PlayableDirector::AudioTrackState tr;
        PlayableDirector::AudioClipState c;
        c.start = 0.0;
        c.end = 0.20;
        c.clip_id = clip->instance_id;
        tr.clips.push_back(std::move(c));
        pd->audio_tracks.push_back(std::move(tr));

        player::director_play(pd);
        auto& clip_st = pd->audio_tracks[0].clips[0];
        expect(clip_st.playing && clip_st.voice && clip_st.voice->active && mixer->position(*clip_st.voice) == 0,
               "short loop AudioTrack starts active at t=0.0s (0 samples)");
        // Advance 0.15s and mix 0.15s of frame-driven audio so mixer position advances past 6000 samples.
        player::director_advance(pd, 0.15);
        audio::end_frame(0.15);
        expect(clip_st.playing && clip_st.voice->active && mixer->position(*clip_st.voice) >= 6000,
               "short loop AudioTrack mixer position advances during normal playback");
        // Advance 0.08s: 0.15 + 0.08 = 0.23 -> wraps mod 0.20 to 0.03s (|0.03 - 0.15| = 0.12 < 0.25!).
        player::director_advance(pd, 0.08);
        expect(clip_st.playing && clip_st.voice->active && std::llabs(mixer->position(*clip_st.voice) - 1440) <= 2,
               "short (< 0.25s) backward loop wrap seeks active AudioTrack voice back to wrapped time (0.03s)");
        player::director_stop(pd);
        expect(!clip_st.playing && !clip_st.voice->active, "Stop clears short-loop AudioTrack voice");
    }

    audio::shutdown();
    flush_graveyard();
    return radical::test::summary("playables_bindings");
}

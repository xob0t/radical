// Unit tests for managed::log_invoke_exception inner-exception logging and CoreLib image lookup
// across both Unity IL2CPP (mscorlib.dll) and dn2cpp (.NET CoreLib: System.Private.CoreLib.dll,
// with or without a mscorlib.dll facade assembly), parent-chain fallback, depth limiting,
// managed::raise CoreLib fallback, and cache reset on managed::reset_for_test / managed::init.
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "core/log.h"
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

const char* kLog = "exception_logging_test.log";

std::string read_log() {
    log_flush();
    std::ifstream f(kLog, std::ios::binary);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// ---- Minimal fake IL2CPP / dn2cpp runtime ----

struct FakeField {
    const char* name;
    size_t offset;
    int slot;  // 0 = inner_a, 1 = inner_b (lets reset tests verify which FieldInfo* was used)
};

struct FakeMethod {
    const char* name;
    bool invokable;
};

struct FakeClass {
    const char* ns;
    const char* name;
    FakeClass* parent = nullptr;
    const Il2CppImage* image = nullptr;
    std::vector<FakeField> fields;
    std::vector<FakeMethod> methods;
};

struct FakeImage {
    const char* name;
    std::vector<FakeClass*> classes;
};

struct FakeAssembly {
    FakeImage* image;
};

struct FakeException {
    FakeClass* klass = nullptr;
    std::string formatted;
    std::string stack;
    FakeException* inner_a = nullptr;
    FakeException* inner_b = nullptr;
};

struct RaisedInfo {
    const Il2CppImage* image = nullptr;
    std::string ns;
    std::string name;
    std::string msg;
};

std::vector<const Il2CppAssembly*> g_assemblies;
RaisedInfo g_last_raised;

Il2CppClass* as_cls(FakeClass* k) { return reinterpret_cast<Il2CppClass*>(k); }
FakeClass* from_cls(Il2CppClass* k) { return reinterpret_cast<FakeClass*>(k); }
const Il2CppImage* as_img(FakeImage* i) { return reinterpret_cast<const Il2CppImage*>(i); }
const FakeImage* from_img(const Il2CppImage* i) { return reinterpret_cast<const FakeImage*>(i); }
Il2CppException* as_exc(FakeException* e) { return reinterpret_cast<Il2CppException*>(e); }
const FakeException* from_exc(const Il2CppException* e) { return reinterpret_cast<const FakeException*>(e); }
const MethodInfo* as_method(FakeMethod* m) { return reinterpret_cast<const MethodInfo*>(m); }
const FakeMethod* from_method(const MethodInfo* m) { return reinterpret_cast<const FakeMethod*>(m); }

void install_fake_runtime() {
    il2cpp::il2cpp_domain_get = []() -> Il2CppDomain* {
        static int dummy = 0;
        return reinterpret_cast<Il2CppDomain*>(&dummy);
    };
    il2cpp::il2cpp_domain_get_assemblies = [](const Il2CppDomain*, size_t* size) -> const Il2CppAssembly** {
        if (size) *size = g_assemblies.size();
        return g_assemblies.empty() ? nullptr : g_assemblies.data();
    };
    il2cpp::il2cpp_assembly_get_image = [](const Il2CppAssembly* a) -> const Il2CppImage* {
        return a ? as_img(reinterpret_cast<const FakeAssembly*>(a)->image) : nullptr;
    };
    il2cpp::il2cpp_image_get_name = [](const Il2CppImage* img) -> const char* {
        return img ? from_img(img)->name : "";
    };
    il2cpp::il2cpp_class_from_name = [](const Il2CppImage* img, const char* ns, const char* name) -> Il2CppClass* {
        if (!img || !name) return nullptr;
        const char* want_ns = ns ? ns : "";
        for (FakeClass* c : from_img(img)->classes) {
            if (std::strcmp(c->ns ? c->ns : "", want_ns) == 0 && std::strcmp(c->name, name) == 0) return as_cls(c);
        }
        return nullptr;
    };
    il2cpp::il2cpp_class_get_name = [](Il2CppClass* k) -> const char* { return k ? from_cls(k)->name : ""; };
    il2cpp::il2cpp_class_get_namespace = [](Il2CppClass* k) -> const char* { return k ? from_cls(k)->ns : ""; };
    il2cpp::il2cpp_class_get_parent = [](Il2CppClass* k) -> Il2CppClass* {
        return k ? as_cls(from_cls(k)->parent) : nullptr;
    };
    il2cpp::il2cpp_class_get_declaring_type = [](Il2CppClass*) -> Il2CppClass* { return nullptr; };
    il2cpp::il2cpp_class_get_image = [](Il2CppClass* k) -> const Il2CppImage* {
        return k ? from_cls(k)->image : nullptr;
    };
    il2cpp::il2cpp_class_get_fields = [](Il2CppClass*, void**) -> FieldInfo* { return nullptr; };
    il2cpp::il2cpp_class_get_field_from_name = [](Il2CppClass* k, const char* name) -> FieldInfo* {
        if (!k || !name) return nullptr;
        for (FakeField& f : from_cls(k)->fields) {
            if (std::strcmp(f.name, name) == 0) return reinterpret_cast<FieldInfo*>(&f);
        }
        return nullptr;
    };
    il2cpp::il2cpp_field_get_offset = [](FieldInfo* f) -> size_t {
        return f ? reinterpret_cast<FakeField*>(f)->offset : 0;
    };
    il2cpp::il2cpp_field_get_value = [](Il2CppObject* obj, FieldInfo* field, void* out) {
        if (!obj || !field || !out) return;
        auto* ex = reinterpret_cast<FakeException*>(obj);
        auto* ff = reinterpret_cast<FakeField*>(field);
        FakeException* val = (ff->slot == 0) ? ex->inner_a : ex->inner_b;
        std::memcpy(out, &val, sizeof(val));
    };
    il2cpp::il2cpp_class_get_method_from_name = [](Il2CppClass* k, const char* name, int) -> const MethodInfo* {
        for (FakeClass* cur = from_cls(k); cur; cur = cur->parent) {
            for (FakeMethod& m : cur->methods) {
                if (std::strcmp(m.name, name) == 0) return as_method(&m);
            }
        }
        return nullptr;
    };
    il2cpp::il2cpp_method_get_class = [](const MethodInfo*) -> Il2CppClass* { return nullptr; };
    il2cpp::il2cpp_method_get_name = [](const MethodInfo* m) -> const char* {
        return m ? from_method(m)->name : "";
    };
    il2cpp::il2cpp_object_get_class = [](Il2CppObject* obj) -> Il2CppClass* {
        return obj ? as_cls(reinterpret_cast<FakeException*>(obj)->klass) : nullptr;
    };
    il2cpp::il2cpp_format_exception = [](const Il2CppException* ex, char* buf, int sz) {
        if (!buf || sz <= 0) return;
        const FakeException* fe = from_exc(ex);
        std::snprintf(buf, size_t(sz), "%s", fe ? fe->formatted.c_str() : "");
    };
    il2cpp::il2cpp_format_stack_trace = [](const Il2CppException* ex, char* buf, int sz) {
        if (!buf || sz <= 0) return;
        const FakeException* fe = from_exc(ex);
        std::snprintf(buf, size_t(sz), "%s", fe ? fe->stack.c_str() : "");
    };
    il2cpp::radical_method_invokable = [](const MethodInfo* m) -> bool {
        return m ? from_method(m)->invokable : false;
    };
    il2cpp::il2cpp_exception_from_name_msg = [](const Il2CppImage* img, const char* ns, const char* name,
                                                const char* msg) -> Il2CppException* {
        g_last_raised = {img, ns ? ns : "", name ? name : "", msg ? msg : ""};
        return reinterpret_cast<Il2CppException*>(&g_last_raised);
    };
    il2cpp::il2cpp_raise_exception = [](Il2CppException* ex) { throw reinterpret_cast<const RaisedInfo*>(ex); };
}

void set_assemblies(std::initializer_list<FakeAssembly*> list) {
    g_assemblies.clear();
    for (FakeAssembly* a : list) g_assemblies.push_back(reinterpret_cast<const Il2CppAssembly*>(a));
}

bool try_raise(const char* ns, const char* name, const char* msg) {
    g_last_raised = {};
    try {
        managed::raise(ns, name, msg);
    } catch (const RaisedInfo*) {
        return true;
    }
    return false;
}

}  // namespace

RADICAL_TEST_MAIN() {
    std::remove(kLog);
    log_open(kLog);
    install_fake_runtime();

    // 1. Unity IL2CPP layout: System.Exception lives in mscorlib.dll.
    {
        managed::reset_for_test();
        FakeImage mscorlib{"mscorlib.dll", {}};
        FakeClass sys_exc{"System", "Exception", nullptr, as_img(&mscorlib), {{"_innerException", 16, 0}}, {}};
        FakeClass type_init{"System", "TypeInitializationException", &sys_exc, as_img(&mscorlib), {}, {}};
        FakeClass invalid_op{"System", "InvalidOperationException", &sys_exc, as_img(&mscorlib), {}, {}};
        mscorlib.classes = {&sys_exc, &type_init, &invalid_op};
        FakeAssembly mscorlib_asm{&mscorlib};
        set_assemblies({&mscorlib_asm});

        expect(managed::find_class("mscorlib.dll", "System", "Exception") == as_cls(&sys_exc),
               "IL2CPP: find_class(mscorlib.dll, System, Exception) resolves System.Exception");
        expect(managed::find_class("System.Private.CoreLib.dll", "System", "Exception") == nullptr,
               "IL2CPP: find_class(System.Private.CoreLib.dll, System, Exception) is null");
        expect(managed::find_class("System", "Exception") == as_cls(&sys_exc),
               "IL2CPP: find_class(System, Exception) resolves System.Exception");

        FakeException inner2{&invalid_op, "System.ArgumentNullException: missing config", "  at Config.Load()", nullptr,
                             nullptr};
        FakeException inner1{&invalid_op, "System.InvalidOperationException: bad state", "  at Boot..cctor()", &inner2,
                             nullptr};
        FakeException outer{&type_init,
                            "System.TypeInitializationException: The type initializer for 'Boot' threw an exception.",
                            "  at Entry.Start()", &inner1, nullptr};

        const size_t before = read_log().size();
        managed::log_invoke_exception(nullptr, as_exc(&outer), "IL2CPP.Start");
        const std::string delta = read_log().substr(before);

        expect(delta.find("exception in IL2CPP.Start") != std::string::npos &&
                   delta.find("System.TypeInitializationException: The type initializer for 'Boot' threw an exception.") !=
                       std::string::npos,
               "IL2CPP: outer TypeInitializationException is logged");
        expect(delta.find("inner exception 1: System.InvalidOperationException: bad state") != std::string::npos,
               "IL2CPP: inner exception 1 is logged");
        expect(delta.find("at Boot..cctor()") != std::string::npos, "IL2CPP: inner exception 1 stack is logged");
        expect(delta.find("inner exception 2: System.ArgumentNullException: missing config") != std::string::npos,
               "IL2CPP: inner exception 2 is logged");

        expect(try_raise("System", "UnregisteredException", "il2cpp boom") && g_last_raised.image == as_img(&mscorlib),
               "IL2CPP: managed::raise falls back to mscorlib.dll image");
    }

    // 2. dn2cpp layout (.NET 11 CoreLib): System.Exception lives in System.Private.CoreLib.dll (no mscorlib.dll).
    {
        managed::reset_for_test();
        FakeImage corelib{"System.Private.CoreLib.dll", {}};
        FakeClass sys_exc{
            "System", "Exception", nullptr, as_img(&corelib), {{"_innerException", 24, 0}}, {{"get_StackTrace", false}}};
        FakeClass type_init{"System", "TypeInitializationException", &sys_exc, as_img(&corelib), {}, {}};
        FakeClass fnf{"System.IO", "FileNotFoundException", &sys_exc, as_img(&corelib), {}, {}};
        corelib.classes = {&sys_exc, &type_init, &fnf};
        FakeAssembly corelib_asm{&corelib};
        set_assemblies({&corelib_asm});

        expect(managed::find_class("mscorlib.dll", "System", "Exception") == nullptr,
               "dn2cpp: find_class(mscorlib.dll, System, Exception) is null");
        expect(managed::find_class("System.Private.CoreLib.dll", "System", "Exception") == as_cls(&sys_exc),
               "dn2cpp: find_class(System.Private.CoreLib.dll, System, Exception) resolves System.Exception");
        expect(managed::find_class("System", "Exception") == as_cls(&sys_exc),
               "dn2cpp: find_class(System, Exception) resolves System.Exception");

        FakeException inner{&fnf, "System.IO.FileNotFoundException: Could not load file 'save.dat'",
                            "  at SaveData..cctor()", nullptr, nullptr};
        FakeException outer{&type_init,
                            "System.TypeInitializationException: The type initializer for 'SaveData' threw an exception.",
                            "  at Game.Awake()", &inner, nullptr};

        const size_t before = read_log().size();
        managed::log_invoke_exception(nullptr, as_exc(&outer), "dn2cpp.Awake");
        const std::string delta = read_log().substr(before);

        expect(delta.find("exception in dn2cpp.Awake") != std::string::npos &&
                   delta.find("System.TypeInitializationException: The type initializer for 'SaveData' threw an exception.") !=
                       std::string::npos,
               "dn2cpp: outer TypeInitializationException is logged");
        expect(delta.find("inner exception 1: System.IO.FileNotFoundException: Could not load file 'save.dat'") !=
                   std::string::npos,
               "dn2cpp: inner exception 1 is logged via System.Private.CoreLib.dll");
        expect(delta.find("at SaveData..cctor()") != std::string::npos,
               "dn2cpp: inner exception 1 stack is formatted via il2cpp_format_stack_trace");

        expect(try_raise("System", "UnregisteredException", "dn2cpp boom") && g_last_raised.image == as_img(&corelib),
               "dn2cpp: managed::raise falls back to System.Private.CoreLib.dll image");
    }

    // 3. dn2cpp with a mscorlib.dll type-forwarder facade loaded BEFORE System.Private.CoreLib.dll.
    {
        managed::reset_for_test();
        FakeImage mscorlib_facade{"mscorlib.dll", {}};  // facade has no System.Exception definition
        FakeImage corelib{"System.Private.CoreLib.dll", {}};
        FakeClass sys_exc{"System", "Exception", nullptr, as_img(&corelib), {{"_innerException", 24, 0}}, {}};
        FakeClass type_init{"System", "TypeInitializationException", &sys_exc, as_img(&corelib), {}, {}};
        corelib.classes = {&sys_exc, &type_init};
        FakeAssembly facade_asm{&mscorlib_facade};
        FakeAssembly corelib_asm{&corelib};
        set_assemblies({&facade_asm, &corelib_asm});

        expect(managed::find_class("mscorlib.dll", "System", "Exception") == nullptr,
               "dn2cpp+facade: mscorlib.dll facade does not define System.Exception");
        expect(managed::find_class("System.Private.CoreLib.dll", "System", "Exception") == as_cls(&sys_exc),
               "dn2cpp+facade: System.Private.CoreLib.dll defines System.Exception");

        FakeException inner{&sys_exc, "System.FormatException: bad guid", "  at Ids..cctor()", nullptr, nullptr};
        FakeException outer{&type_init,
                            "System.TypeInitializationException: The type initializer for 'Ids' threw an exception.",
                            "  at Menu.Start()", &inner, nullptr};

        const size_t before = read_log().size();
        managed::log_invoke_exception(nullptr, as_exc(&outer), "dn2cppFacade.Start");
        const std::string delta = read_log().substr(before);

        expect(delta.find("inner exception 1: System.FormatException: bad guid") != std::string::npos,
               "dn2cpp+facade: inner exception 1 is logged despite empty mscorlib.dll facade");
        expect(try_raise("System", "UnregisteredException", "facade boom") && g_last_raised.image == as_img(&corelib),
               "dn2cpp+facade: managed::raise prefers System.Private.CoreLib.dll over mscorlib.dll facade");
    }

    // 4. Parent-chain fallback when no assembly exposes System.Exception by name + depth cap (max 4).
    {
        managed::reset_for_test();
        set_assemblies({});  // empty domain
        FakeClass sys_exc{"System", "Exception", nullptr, nullptr, {{"_innerException", 24, 0}}, {}};
        FakeClass sys_sys_exc{"System", "SystemException", &sys_exc, nullptr, {}, {}};
        FakeClass type_init{"System", "TypeInitializationException", &sys_sys_exc, nullptr, {}, {}};

        FakeException e5{&sys_exc, "System.Exception: depth-5-should-not-log", "", nullptr, nullptr};
        FakeException e4{&sys_exc, "System.Exception: depth-4", "", &e5, nullptr};
        FakeException e3{&sys_exc, "System.Exception: depth-3", "", &e4, nullptr};
        FakeException e2{&sys_exc, "System.Exception: depth-2", "", &e3, nullptr};
        FakeException e1{&sys_exc, "System.Exception: depth-1", "", &e2, nullptr};
        FakeException outer{&type_init, "System.TypeInitializationException: deep chain", "", &e1, nullptr};

        const size_t before = read_log().size();
        managed::log_invoke_exception(nullptr, as_exc(&outer), "ParentWalk.Start");
        const std::string delta = read_log().substr(before);

        expect(delta.find("inner exception 1: System.Exception: depth-1") != std::string::npos,
               "parent-chain fallback: inner exception 1 logged without assembly table");
        expect(delta.find("inner exception 4: System.Exception: depth-4") != std::string::npos,
               "depth cap: inner exception 4 is logged");
        expect(delta.find("depth-5-should-not-log") == std::string::npos,
               "depth cap: inner exception 5 is not logged");
    }

    // 5. Cache reset verification: without calling reset_for_test(), switching runtimes and calling
    // managed::init() clears g_images and g_inner_exception_field so inner_field re-resolves to the
    // new runtime's FieldInfo* (reading slot 1 instead of slot 0).
    {
        FakeImage corelib_b{"System.Private.CoreLib.dll", {}};
        FakeClass sys_exc_b{"System", "Exception", nullptr, as_img(&corelib_b), {{"_innerException", 32, 1}}, {}};
        FakeClass type_init_b{"System", "TypeInitializationException", &sys_exc_b, as_img(&corelib_b), {}, {}};
        corelib_b.classes = {&sys_exc_b, &type_init_b};

        FakeImage engine{"UnityEngine.CoreModule.dll", {}};
        FakeClass u_obj{"UnityEngine", "Object", nullptr, as_img(&engine), {{"m_CachedPtr", 16, 0}}, {}};
        FakeClass u_go{"UnityEngine", "GameObject", &u_obj, as_img(&engine), {}, {}};
        FakeClass u_comp{"UnityEngine", "Component", &u_obj, as_img(&engine), {}, {}};
        FakeClass u_xform{"UnityEngine", "Transform", &u_comp, as_img(&engine), {}, {}};
        FakeClass u_beh{"UnityEngine", "Behaviour", &u_comp, as_img(&engine), {}, {}};
        FakeClass u_mb{"UnityEngine", "MonoBehaviour", &u_beh, as_img(&engine), {}, {}};
        FakeClass u_cam{"UnityEngine", "Camera", &u_beh, as_img(&engine), {}, {}};
        engine.classes = {&u_obj, &u_go, &u_comp, &u_xform, &u_beh, &u_mb, &u_cam};

        FakeAssembly corelib_b_asm{&corelib_b};
        FakeAssembly engine_asm{&engine};
        set_assemblies({&corelib_b_asm, &engine_asm});

        expect(managed::init(), "managed::init() succeeds and resets cached g_images + inner_field");

        FakeException stale_inner{&sys_exc_b, "System.Exception: stale slot 0", "", nullptr, nullptr};
        FakeException fresh_inner{&sys_exc_b, "System.Exception: fresh slot 1", "", nullptr, nullptr};
        FakeException outer{&type_init_b, "System.TypeInitializationException: post-init", "", &stale_inner,
                            &fresh_inner};

        const size_t before = read_log().size();
        managed::log_invoke_exception(nullptr, as_exc(&outer), "Reload.Start");
        const std::string delta = read_log().substr(before);

        expect(delta.find("inner exception 1: System.Exception: fresh slot 1") != std::string::npos,
               "reload/init reset: uses new runtime's _innerException FieldInfo*");
        expect(delta.find("stale slot 0") == std::string::npos,
               "reload/init reset: does not reuse stale FieldInfo* from previous runtime");
    }

    log_close();
    std::remove(kLog);
    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}

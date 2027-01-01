// End-to-end host test: loads a dn2cpp-compiled GameAssembly.dll through Radical's
// real runtime/scripting/il2cpp_api.cpp loader and verifies icalls, fields,
// [SerializeField], il2cpp_runtime_invoke, exceptions, arrays, strings, and GCHandles.
#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "scripting/il2cpp_api.h"

namespace {

int g_native_add_calls = 0;
std::string g_last_report;

int32_t native_add_icall(int32_t a, int32_t b) {
    g_native_add_calls++;
    return a + b + 1000;
}

void native_report_icall(Il2CppString* s) {
    if (!s) return;
    int32_t len = il2cpp::il2cpp_string_length(s);
    const Il2CppChar* chars = il2cpp::il2cpp_string_chars(s);
    g_last_report.clear();
    for (int32_t i = 0; i < len; ++i) g_last_report.push_back(static_cast<char>(chars[i] & 0x7F));
}

int32_t nested_scale_icall(int32_t v, int32_t mode) { return v * 10 + mode; }

int32_t virtual_scale_icall(Il2CppObject* self, int32_t v) { return self ? v * 10 : -1; }

int32_t lazy_icall_v1(int32_t v) { return v * 3; }
int32_t lazy_icall_v2(int32_t v) { return v * 99; }

// managed::class_full_name / type_full_name: Ns.Outer/Inner, through il2cpp_class_get_declaring_type.
std::string class_full_name(Il2CppClass* klass) {
    std::string name = il2cpp::il2cpp_class_get_name(klass);
    Il2CppClass* outer = klass;
    while (Il2CppClass* decl = il2cpp::il2cpp_class_get_declaring_type(outer)) {
        name = std::string(il2cpp::il2cpp_class_get_name(decl)) + "/" + name;
        outer = decl;
    }
    const char* ns = il2cpp::il2cpp_class_get_namespace(outer);
    return ns && *ns ? std::string(ns) + "." + name : name;
}

// managed::method_full_name, the name Radical binds every engine icall under.
std::string method_full_name(const MethodInfo* m) {
    std::string s = class_full_name(il2cpp::il2cpp_method_get_class(m)) + "::" + il2cpp::il2cpp_method_get_name(m) + "(";
    for (uint32_t i = 0; i < il2cpp::il2cpp_method_get_param_count(m); i++) {
        if (i) s += ",";
        s += class_full_name(il2cpp::il2cpp_class_from_type(il2cpp::il2cpp_method_get_param(m, i)));
    }
    return s + ")";
}

void* resolve_export(const char* name, void* ctx) {
    return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(ctx), name));
}

Il2CppClass* find_class_any(const char* ns, const char* name) {
    size_t count = 0;
    const Il2CppAssembly** asms = il2cpp::il2cpp_domain_get_assemblies(il2cpp::il2cpp_domain_get(), &count);
    for (size_t i = 0; i < count; ++i) {
        const Il2CppImage* img = il2cpp::il2cpp_assembly_get_image(asms[i]);
        if (Il2CppClass* k = il2cpp::il2cpp_class_from_name(img, ns, name)) return k;
    }
    return nullptr;
}

#define CHECK(cond, msg)                                                   \
    do {                                                                   \
        if (!(cond)) {                                                     \
            std::fprintf(stderr, "FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); \
            return 1;                                                      \
        }                                                                  \
    } while (0)

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: host_test <GameAssembly.dll>\n");
        return 2;
    }

    HMODULE dll = LoadLibraryA(argv[1]);
    CHECK(dll != nullptr, "LoadLibraryA(GameAssembly.dll)");

    // 1. Verify EVERY required export in RADICAL_IL2CPP_FUNCTIONS resolves!
    CHECK(il2cpp::load(resolve_export, dll), "il2cpp::load resolved all required exports");
    CHECK(il2cpp::il2cpp_array_data_ptr != nullptr, "il2cpp_array_data_ptr exported");

    // 2. Register UnityEngine.Debug InternalCalls before il2cpp_init / invocation.
    il2cpp::il2cpp_add_internal_call("UnityEngine.Debug::NativeAdd",
                                     reinterpret_cast<Il2CppMethodPointer>(&native_add_icall));
    il2cpp::il2cpp_add_internal_call("UnityEngine.Debug::NativeReport",
                                     reinterpret_cast<Il2CppMethodPointer>(&native_report_icall));

    // 3. Boot runtime.
    CHECK(il2cpp::il2cpp_init("RadicalDn2CppHostTest") == 1, "il2cpp_init succeeded");

    // 3a. Cold-start lazy reflection index regression checks (Assembly.GetTypes, Type.DeclaringType,
    // nested-type lookup, HasSameMetadataDefinitionAs, and multi-threaded first-call races).
    // Run BEFORE any other managed probe so the worker threads race on cold index initialization.
    {
        Il2CppClass* early_game_cls = find_class_any("RadicalBridgeTest", "GameBehaviour");
        CHECK(early_game_cls != nullptr, "found RadicalBridgeTest.GameBehaviour for reflection index probe");
        const MethodInfo* idx_m = il2cpp::il2cpp_class_get_method_from_name(early_game_cls, "ReflectionIndexProbe", 0);
        CHECK(idx_m != nullptr, "found GameBehaviour.ReflectionIndexProbe");
        Il2CppException* idx_exc = nullptr;
        Il2CppObject* idx_box = il2cpp::il2cpp_runtime_invoke(idx_m, nullptr, nullptr, &idx_exc);
        if (idx_exc != nullptr) {
            char ibuf[512] = {0};
            il2cpp::il2cpp_format_exception(idx_exc, ibuf, sizeof(ibuf));
            std::fprintf(stderr, "ReflectionIndexProbe threw: %s\n", ibuf);
        }
        CHECK(idx_exc == nullptr && idx_box != nullptr, "ReflectionIndexProbe threw no exception");
        int32_t idx_rc = *static_cast<int32_t*>(il2cpp::il2cpp_object_unbox(idx_box));
        if (idx_rc != 0) std::fprintf(stderr, "ReflectionIndexProbe failed at check code %d\n", idx_rc);
        CHECK(idx_rc == 0, "ReflectionIndexProbe returned 0");

        Il2CppClass* early_cov_cls = find_class_any("RadicalCovariantTest", "CovProbe");
        CHECK(early_cov_cls != nullptr, "found RadicalCovariantTest.CovProbe");
        const MethodInfo* md_m = il2cpp::il2cpp_class_get_method_from_name(early_cov_cls, "RunMetadataDefProbe", 0);
        CHECK(md_m != nullptr, "found CovProbe.RunMetadataDefProbe");
        idx_exc = nullptr;
        Il2CppObject* md_box = il2cpp::il2cpp_runtime_invoke(md_m, nullptr, nullptr, &idx_exc);
        if (idx_exc != nullptr) {
            char mbuf[512] = {0};
            il2cpp::il2cpp_format_exception(idx_exc, mbuf, sizeof(mbuf));
            std::fprintf(stderr, "CovProbe.RunMetadataDefProbe threw: %s\n", mbuf);
        }
        CHECK(idx_exc == nullptr && md_box != nullptr, "CovProbe.RunMetadataDefProbe threw no exception");
        int32_t md_rc = *static_cast<int32_t*>(il2cpp::il2cpp_object_unbox(md_box));
        if (md_rc != 0) std::fprintf(stderr, "CovProbe.RunMetadataDefProbe failed at check code %d\n", md_rc);
        CHECK(md_rc == 0, "CovProbe.RunMetadataDefProbe returned 0");
        std::printf("Lazy reflection index checks (GetTypes, DeclaringType, nested lookup, MetadataDef, races) OK\n");
    }

    // 3b. A nested type's icall, bound the way icalls::bind does: under the full name built from the
    // metadata (declaring types, parameter types), with no short-name fallback registered.
    Il2CppClass* ps_cls = find_class_any("UnityEngine", "ParticleSystem");
    CHECK(ps_cls != nullptr, "found UnityEngine.ParticleSystem");
    Il2CppClass* main_cls = nullptr;
    {
        const Il2CppImage* img = il2cpp::il2cpp_class_get_image(ps_cls);
        for (size_t i = 0, n = il2cpp::il2cpp_image_get_class_count(img); i < n && !main_cls; i++) {
            auto* c = const_cast<Il2CppClass*>(il2cpp::il2cpp_image_get_class(img, i));
            if (il2cpp::il2cpp_class_get_declaring_type(c) == ps_cls &&
                std::strcmp(il2cpp::il2cpp_class_get_name(c), "MainModule") == 0)
                main_cls = c;
        }
    }
    CHECK(main_cls != nullptr, "ParticleSystem/MainModule's declaring type is ParticleSystem");
    CHECK(class_full_name(main_cls) == "UnityEngine.ParticleSystem/MainModule", "nested class full name");
    const MethodInfo* scale_m = il2cpp::il2cpp_class_get_method_from_name(main_cls, "NestedScale", 2);
    CHECK(scale_m != nullptr, "found MainModule.NestedScale(int, Mode)");
    const std::string scale_name = method_full_name(scale_m);
    CHECK(scale_name == "UnityEngine.ParticleSystem/MainModule::NestedScale(System.Int32,UnityEngine.ParticleSystem/Mode)",
          "nested icall full name");
    il2cpp::il2cpp_add_internal_call(scale_name.c_str(), reinterpret_cast<Il2CppMethodPointer>(&nested_scale_icall));
    il2cpp::il2cpp_add_internal_call("UnityEngine.NativeScale::Scale(System.Int32)",
                                    reinterpret_cast<Il2CppMethodPointer>(&virtual_scale_icall));

    // 4. Discover classes & verify inheritance and m_CachedPtr + [SerializeField].
    Il2CppClass* obj_cls = find_class_any("UnityEngine", "Object");
    Il2CppClass* mb_cls = find_class_any("UnityEngine", "MonoBehaviour");
    Il2CppClass* sf_cls = find_class_any("UnityEngine", "SerializeField");
    Il2CppClass* game_cls = find_class_any("RadicalBridgeTest", "GameBehaviour");
    CHECK(obj_cls != nullptr, "found UnityEngine.Object");
    CHECK(mb_cls != nullptr, "found UnityEngine.MonoBehaviour");
    CHECK(sf_cls != nullptr, "found UnityEngine.SerializeField");
    CHECK(game_cls != nullptr, "found RadicalBridgeTest.GameBehaviour");
    CHECK(il2cpp::il2cpp_class_is_subclass_of(game_cls, mb_cls, false), "GameBehaviour : MonoBehaviour");
    CHECK(il2cpp::il2cpp_class_is_subclass_of(game_cls, obj_cls, false), "GameBehaviour : Object");

    FieldInfo* cached_ptr_f = il2cpp::il2cpp_class_get_field_from_name(obj_cls, "m_CachedPtr");
    CHECK(cached_ptr_f != nullptr, "found UnityEngine.Object.m_CachedPtr");
    CHECK(il2cpp::il2cpp_field_get_offset(cached_ptr_f) >= sizeof(void*), "m_CachedPtr offset past object header");

    FieldInfo* hp_f = il2cpp::il2cpp_class_get_field_from_name(game_cls, "hp");
    FieldInfo* label_f = il2cpp::il2cpp_class_get_field_from_name(game_cls, "label");
    CHECK(hp_f != nullptr && label_f != nullptr, "found GameBehaviour.hp and label");
    CHECK(il2cpp::il2cpp_field_has_attribute(hp_f, sf_cls), "hp has [SerializeField]");
    CHECK(!il2cpp::il2cpp_field_has_attribute(label_f, sf_cls), "label does not have [SerializeField]");

    // 4b. A class's [RequireComponent] attributes, constructed as player::add_component reads them.
    {
        Il2CppClass* proxy_cls = find_class_any("RadicalBridgeTest", "TriggerProxy");
        Il2CppClass* req_cls = find_class_any("UnityEngine", "RequireComponent");
        Il2CppClass* rb_cls = find_class_any("UnityEngine", "Rigidbody");
        Il2CppClass* sphere_cls = find_class_any("UnityEngine", "SphereCollider");
        CHECK(proxy_cls && req_cls && rb_cls && sphere_cls, "found TriggerProxy, RequireComponent and its types");
        CHECK(il2cpp::radical_custom_attrs_of_type != nullptr, "radical_custom_attrs_of_type resolves");
        FieldInfo* type_f[3] = {il2cpp::il2cpp_class_get_field_from_name(req_cls, "m_Type0"),
                                il2cpp::il2cpp_class_get_field_from_name(req_cls, "m_Type1"),
                                il2cpp::il2cpp_class_get_field_from_name(req_cls, "m_Type2")};
        CHECK(type_f[0] && type_f[1] && type_f[2], "found RequireComponent.m_Type0..2");
        g_last_report.clear();
        Il2CppArray* attrs = il2cpp::radical_custom_attrs_of_type(proxy_cls, req_cls);
        CHECK(attrs != nullptr && il2cpp::il2cpp_array_length(attrs) == 2, "TriggerProxy: 2 RequireComponent attributes");
        CHECK(g_last_report.empty(), "the unrelated [EngineCalling] attribute was not constructed");
        auto** items = static_cast<Il2CppObject**>(il2cpp::il2cpp_array_data_ptr(attrs));
        int sphere = 0, rb = 0, null_types = 0;
        for (uint32_t i = 0; i < 2; ++i) {
            CHECK(items[i] && il2cpp::il2cpp_object_get_class(items[i]) == req_cls, "attribute is a RequireComponent");
            for (FieldInfo* f : type_f) {
                Il2CppReflectionType* t = nullptr;
                il2cpp::il2cpp_field_get_value(items[i], f, &t);
                Il2CppClass* k = t ? il2cpp::il2cpp_class_from_system_type(t) : nullptr;
                if (!t) null_types++;
                else if (k == sphere_cls) sphere++;
                else if (k == rb_cls) rb++;
            }
        }
        CHECK(sphere == 2 && rb == 1 && null_types == 3, "RequireComponent types: SphereCollider x2, Rigidbody x1");
        Il2CppArray* game_attrs = il2cpp::radical_custom_attrs_of_type(game_cls, req_cls);
        CHECK(game_attrs && il2cpp::il2cpp_array_length(game_attrs) == 0, "GameBehaviour declares no RequireComponent");
        // Asked for [EngineCalling] itself, the bridge constructs it, which throws: a failed lookup, not "none".
        Il2CppClass* engine_attr_cls = find_class_any("RadicalBridgeTest", "EngineCallingAttribute");
        CHECK(engine_attr_cls != nullptr, "found EngineCallingAttribute");
        Il2CppArray* thrown = il2cpp::radical_custom_attrs_of_type(proxy_cls, engine_attr_cls);
        CHECK(thrown == nullptr && g_last_report == "EngineCallingAttribute constructed",
              "a lookup whose attribute constructor throws returns null");
        std::printf("RequireComponent attributes OK\n");
    }

    // 4c. il2cpp_class_from_name() top-level-only semantics: nested classes (global namespace,
    //     named namespace, and nested-in-generic with declaring_type == nullptr) and closed generic
    //     instantiations must never shadow top-level classes or match (ns, name), while
    //     il2cpp_image_get_class() iteration still exposes all nested & generic classes.
    {
        const Il2CppImage* game_img = il2cpp::il2cpp_class_get_image(game_cls);
        CHECK(game_img != nullptr, "GameBehaviour has an image");

        // Invoke TouchClassFromNameTargets() to confirm all fixtures are live and callable.
        const MethodInfo* touch_m = il2cpp::il2cpp_class_get_method_from_name(game_cls, "TouchClassFromNameTargets", 0);
        CHECK(touch_m != nullptr, "found GameBehaviour.TouchClassFromNameTargets");
        Il2CppException* touch_exc = nullptr;
        Il2CppObject* touch_box = il2cpp::il2cpp_runtime_invoke(touch_m, nullptr, nullptr, &touch_exc);
        CHECK(touch_exc == nullptr && touch_box != nullptr, "TouchClassFromNameTargets succeeded");
        // 111 + 222 + 333 + 777 + 888 + 444 + 555 + 666 + 1 + 10 + 2 = 4009
        CHECK(*static_cast<int32_t*>(il2cpp::il2cpp_object_unbox(touch_box)) == 4009,
              "TouchClassFromNameTargets == 4009");

        // Global namespace: AAAOuter/ShadowTarget must NOT shadow top-level ShadowTarget.
        Il2CppClass* aaa_outer = il2cpp::il2cpp_class_from_name(game_img, "", "AAAOuter");
        Il2CppClass* top_shadow = il2cpp::il2cpp_class_from_name(game_img, "", "ShadowTarget");
        CHECK(aaa_outer != nullptr && top_shadow != nullptr, "found global AAAOuter and ShadowTarget");
        CHECK(il2cpp::il2cpp_class_get_declaring_type(top_shadow) == nullptr,
              "il2cpp_class_from_name(\"\", \"ShadowTarget\") returned top-level class (declaring_type == nullptr)");
        const MethodInfo* top_marker = il2cpp::il2cpp_class_get_method_from_name(top_shadow, "TopLevelMarker", 0);
        CHECK(top_marker != nullptr, "top-level ShadowTarget has TopLevelMarker");
        CHECK(il2cpp::il2cpp_class_get_method_from_name(top_shadow, "NestedMarker", 0) == nullptr,
              "top-level ShadowTarget is not AAAOuter/ShadowTarget");
        Il2CppObject* tm_box = il2cpp::il2cpp_runtime_invoke(top_marker, nullptr, nullptr, &touch_exc);
        CHECK(touch_exc == nullptr && tm_box != nullptr &&
                  *static_cast<int32_t*>(il2cpp::il2cpp_object_unbox(tm_box)) == 333,
              "ShadowTarget.TopLevelMarker() == 333");

        // Global nested-only class must not match il2cpp_class_from_name, but MUST remain discoverable
        // via il2cpp_image_get_class() iteration alongside AAAOuter/ShadowTarget.
        CHECK(il2cpp::il2cpp_class_from_name(game_img, "", "OnlyNestedClass") == nullptr,
              "il2cpp_class_from_name(\"\", \"OnlyNestedClass\") == nullptr");

        // Global nested inside generic outer (declaring_type == nullptr, il_flags NestedPublic) must
        // NOT shadow top-level GenericNestedTarget.
        Il2CppClass* gen_top = il2cpp::il2cpp_class_from_name(game_img, "", "GenericNestedTarget");
        CHECK(gen_top != nullptr && il2cpp::il2cpp_class_get_declaring_type(gen_top) == nullptr,
              "il2cpp_class_from_name(\"\", \"GenericNestedTarget\") returned top-level class");
        const MethodInfo* gen_top_m = il2cpp::il2cpp_class_get_method_from_name(gen_top, "TopLevelMarker", 0);
        CHECK(gen_top_m != nullptr, "top-level GenericNestedTarget has TopLevelMarker");
        Il2CppObject* gm_box = il2cpp::il2cpp_runtime_invoke(gen_top_m, nullptr, nullptr, &touch_exc);
        CHECK(touch_exc == nullptr && gm_box != nullptr &&
                  *static_cast<int32_t*>(il2cpp::il2cpp_object_unbox(gm_box)) == 888,
              "GenericNestedTarget.TopLevelMarker() == 888");

        // Named namespace: RadicalBridgeTest.AAANsOuter/NsShadowTarget must NOT shadow NsShadowTarget.
        Il2CppClass* ns_outer = il2cpp::il2cpp_class_from_name(game_img, "RadicalBridgeTest", "AAANsOuter");
        Il2CppClass* ns_top = il2cpp::il2cpp_class_from_name(game_img, "RadicalBridgeTest", "NsShadowTarget");
        CHECK(ns_outer != nullptr && ns_top != nullptr, "found RadicalBridgeTest.AAANsOuter and NsShadowTarget");
        CHECK(il2cpp::il2cpp_class_get_declaring_type(ns_top) == nullptr,
              "il2cpp_class_from_name(\"RadicalBridgeTest\", \"NsShadowTarget\") returned top-level class");
        const MethodInfo* ns_top_m = il2cpp::il2cpp_class_get_method_from_name(ns_top, "TopLevelMarker", 0);
        CHECK(ns_top_m != nullptr &&
                  il2cpp::il2cpp_class_get_method_from_name(ns_top, "NestedMarker", 0) == nullptr,
              "top-level NsShadowTarget has TopLevelMarker and not NestedMarker");
        Il2CppObject* nm_box = il2cpp::il2cpp_runtime_invoke(ns_top_m, nullptr, nullptr, &touch_exc);
        CHECK(touch_exc == nullptr && nm_box != nullptr &&
                  *static_cast<int32_t*>(il2cpp::il2cpp_object_unbox(nm_box)) == 666,
              "NsShadowTarget.TopLevelMarker() == 666");
        CHECK(il2cpp::il2cpp_class_from_name(game_img, "RadicalBridgeTest", "NsOnlyNestedClass") == nullptr,
              "il2cpp_class_from_name(\"RadicalBridgeTest\", \"NsOnlyNestedClass\") == nullptr");

        // Verify il2cpp_image_get_class() still returns nested classes and closed generics.
        Il2CppClass* nested_global_shadow = nullptr;
        Il2CppClass* nested_global_only = nullptr;
        Il2CppClass* nested_ns_shadow = nullptr;
        Il2CppClass* nested_ns_only = nullptr;
        int closed_generic_holder_count = 0;
        for (size_t i = 0, n = il2cpp::il2cpp_image_get_class_count(game_img); i < n; ++i) {
            auto* c = const_cast<Il2CppClass*>(il2cpp::il2cpp_image_get_class(game_img, i));
            if (!c) continue;
            Il2CppClass* decl = il2cpp::il2cpp_class_get_declaring_type(c);
            const char* cname = il2cpp::il2cpp_class_get_name(c);
            if (decl == aaa_outer && std::strcmp(cname, "ShadowTarget") == 0) nested_global_shadow = c;
            if (decl == aaa_outer && std::strcmp(cname, "OnlyNestedClass") == 0) nested_global_only = c;
            if (decl == ns_outer && std::strcmp(cname, "NsShadowTarget") == 0) nested_ns_shadow = c;
            if (decl == ns_outer && std::strcmp(cname, "NsOnlyNestedClass") == 0) nested_ns_only = c;
            if (std::strcmp(il2cpp::il2cpp_class_get_namespace(c), "RadicalBridgeTest") == 0 &&
                std::strcmp(cname, "GenericHolder`1") == 0 &&
                il2cpp::il2cpp_type_get_type(il2cpp::il2cpp_class_get_type(c)) == 0x15) {
                ++closed_generic_holder_count;
            }
        }
        CHECK(nested_global_shadow != nullptr && nested_global_shadow != top_shadow &&
                  il2cpp::il2cpp_class_get_method_from_name(nested_global_shadow, "NestedMarker", 0) != nullptr,
              "il2cpp_image_get_class still exposes AAAOuter/ShadowTarget with declaring_type == AAAOuter");
        CHECK(nested_global_only != nullptr,
              "il2cpp_image_get_class still exposes AAAOuter/OnlyNestedClass with declaring_type == AAAOuter");
        CHECK(nested_ns_shadow != nullptr && nested_ns_shadow != ns_top &&
                  il2cpp::il2cpp_class_get_method_from_name(nested_ns_shadow, "NestedMarker", 0) != nullptr,
              "il2cpp_image_get_class still exposes AAANsOuter/NsShadowTarget with declaring_type == AAANsOuter");
        CHECK(nested_ns_only != nullptr,
              "il2cpp_image_get_class still exposes AAANsOuter/NsOnlyNestedClass with declaring_type == AAANsOuter");
        CHECK(closed_generic_holder_count >= 2,
              "il2cpp_image_get_class still exposes closed GenericHolder<int> and GenericHolder<string>");

        // Closed generic instantiations must never be returned by il2cpp_class_from_name().
        Il2CppClass* gh_cls = il2cpp::il2cpp_class_from_name(game_img, "RadicalBridgeTest", "GenericHolder`1");
        CHECK(gh_cls == nullptr || il2cpp::il2cpp_type_get_type(il2cpp::il2cpp_class_get_type(gh_cls)) != 0x15,
              "il2cpp_class_from_name never returns a closed GenericHolder<T> instantiation (0x15)");
        Il2CppClass* list_lookup = find_class_any("System.Collections.Generic", "List`1");
        CHECK(list_lookup == nullptr || il2cpp::il2cpp_type_get_type(il2cpp::il2cpp_class_get_type(list_lookup)) != 0x15,
              "il2cpp_class_from_name never returns a closed List<T> instantiation (0x15)");

        // Built-in System.* types still resolve cleanly via il2cpp_class_from_name().
        CHECK(find_class_any("System", "Byte") != nullptr, "il2cpp_class_from_name still finds System.Byte");
        CHECK(find_class_any("System", "String") != nullptr, "il2cpp_class_from_name still finds System.String");
        CHECK(find_class_any("System", "Object") != nullptr, "il2cpp_class_from_name still finds System.Object");
        std::printf("il2cpp_class_from_name top-level isolation checks OK\n");
    }

    // 5. Allocate managed wrapper, set hp via field API, call Awake() and FixedUpdateTick(3).
    Il2CppObject* inst = il2cpp::il2cpp_object_new(game_cls);
    CHECK(inst != nullptr, "il2cpp_object_new(GameBehaviour)");
    int32_t hp_val = 42;
    il2cpp::il2cpp_field_set_value(inst, hp_f, &hp_val);
    int32_t hp_read = 0;
    il2cpp::il2cpp_field_get_value(inst, hp_f, &hp_read);
    CHECK(hp_read == 42, "field round-trip hp == 42");

    const MethodInfo* awake_m = il2cpp::il2cpp_class_get_method_from_name(game_cls, "Awake", 0);
    const MethodInfo* tick_m = il2cpp::il2cpp_class_get_method_from_name(game_cls, "FixedUpdateTick", 1);
    const MethodInfo* boom_m = il2cpp::il2cpp_class_get_method_from_name(game_cls, "ThrowBoom", 0);
    CHECK(awake_m != nullptr && tick_m != nullptr && boom_m != nullptr, "found GameBehaviour methods");

    Il2CppException* exc = nullptr;
    il2cpp::il2cpp_runtime_invoke(awake_m, inst, nullptr, &exc);
    CHECK(exc == nullptr, "Awake threw no exception");
    CHECK(g_last_report == "Awake:42", "UnityEngine.Debug::NativeReport received Awake:42");

    int32_t step = 3;
    void* args[1] = {&step};
    Il2CppObject* boxed_ret = il2cpp::il2cpp_runtime_invoke(tick_m, inst, args, &exc);
    CHECK(exc == nullptr && boxed_ret != nullptr, "FixedUpdateTick(3) returned boxed int");
    int32_t ret = *static_cast<int32_t*>(il2cpp::il2cpp_object_unbox(boxed_ret));
    // Expected: icallSum(42+3+1000=1045) + linqSum((1+3+5)*3=27) + finallyHit(100) + _ticks(11 after _ticks++) = 1183
    CHECK(ret == 1183, "FixedUpdateTick(3) == 1183");
    CHECK(g_native_add_calls == 1, "NativeAdd icall invoked once");

    const MethodInfo* trailing_catch_m = il2cpp::il2cpp_class_get_method_from_name(game_cls, "TrailingCatchProbe", 0);
    CHECK(trailing_catch_m != nullptr, "found GameBehaviour.TrailingCatchProbe");
    Il2CppObject* tc_box = il2cpp::il2cpp_runtime_invoke(trailing_catch_m, inst, nullptr, &exc);
    CHECK(exc == nullptr && tc_box != nullptr, "TrailingCatchProbe threw no exception");
    CHECK(*static_cast<int32_t*>(il2cpp::il2cpp_object_unbox(tc_box)) == 0, "TrailingCatchProbe returned 0");

    const MethodInfo* nested_m = il2cpp::il2cpp_class_get_method_from_name(game_cls, "NestedIcall", 1);
    CHECK(nested_m != nullptr, "found GameBehaviour.NestedIcall");
    int32_t nested_v = 7;
    void* nested_args[1] = {&nested_v};
    Il2CppObject* nested_box = il2cpp::il2cpp_runtime_invoke(nested_m, inst, nested_args, &exc);
    if (exc) {
        char nested_buf[512] = {0};
        il2cpp::il2cpp_format_exception(exc, nested_buf, sizeof(nested_buf));
        std::fprintf(stderr, "NestedIcall threw: %s\n", nested_buf);
    }
    CHECK(exc == nullptr && nested_box != nullptr, "NestedIcall resolved the nested-type icall");
    CHECK(*static_cast<int32_t*>(il2cpp::il2cpp_object_unbox(nested_box)) == 71, "NestedScale(7, Mode.On) == 71");

    {
        const MethodInfo* m = il2cpp::il2cpp_class_get_method_from_name(game_cls, "VirtualIcall", 0);
        CHECK(m != nullptr, "found GameBehaviour.VirtualIcall");
        Il2CppObject* result = il2cpp::il2cpp_runtime_invoke(m, nullptr, nullptr, &exc);
        CHECK(!exc && result, "VirtualIcall dispatched through the managed base slot");
        CHECK(*static_cast<int32_t*>(il2cpp::il2cpp_object_unbox(result)) == 77, "managed and native Scale(7) give 7 + 70");
    }

    // 5a. Shared per-icall slot: multi-callsite deduplication, lazy resolution, and missing-icall exception.
    {
        const MethodInfo* add2_m = il2cpp::il2cpp_class_get_method_from_name(game_cls, "NativeAddSecondSite", 2);
        const MethodInfo* lazy_a_m = il2cpp::il2cpp_class_get_method_from_name(game_cls, "CallLazyIcallA", 1);
        const MethodInfo* lazy_b_m = il2cpp::il2cpp_class_get_method_from_name(game_cls, "CallLazyIcallB", 1);
        const MethodInfo* missing_m = il2cpp::il2cpp_class_get_method_from_name(game_cls, "CallMissingIcall", 1);
        CHECK(add2_m && lazy_a_m && lazy_b_m && missing_m, "found shared-icall test methods");

        // Second callsite to NativeAdd works and shares the already-resolved slot.
        int32_t a2 = 5, b2 = 6;
        void* add2_args[2] = {&a2, &b2};
        exc = nullptr;
        Il2CppObject* add2_box = il2cpp::il2cpp_runtime_invoke(add2_m, nullptr, add2_args, &exc);
        CHECK(exc == nullptr && add2_box != nullptr, "NativeAddSecondSite succeeded");
        CHECK(*static_cast<int32_t*>(il2cpp::il2cpp_object_unbox(add2_box)) == 1011, "NativeAddSecondSite(5, 6) == 1011");

        // Unregistered icall throws MissingMethodException naming the icall on every call (never caches null).
        int32_t mv = 7;
        void* mv_args[1] = {&mv};
        for (int attempt = 0; attempt < 2; ++attempt) {
            exc = nullptr;
            Il2CppObject* mres = il2cpp::il2cpp_runtime_invoke(missing_m, nullptr, mv_args, &exc);
            char mbuf[512] = {0};
            if (exc) il2cpp::il2cpp_format_exception(exc, mbuf, sizeof(mbuf));
            CHECK(mres == nullptr && exc != nullptr &&
                      std::strstr(mbuf, "MissingMethodException") != nullptr &&
                      std::strstr(mbuf, "UnityEngine.Debug::NativeMissing(System.Int32)") != nullptr,
                  "missing icall throws MissingMethodException naming the icall");
        }

        // Lazy icall throws before registration (leaving shared slot null), then resolves lazily at
        // CallLazyIcallA and caches into the shared slot so CallLazyIcallB uses the cached v1 pointer
        // even after the registry is overwritten with v2.
        int32_t lv = 5;
        void* lv_args[1] = {&lv};
        exc = nullptr;
        Il2CppObject* pre_res = il2cpp::il2cpp_runtime_invoke(lazy_a_m, nullptr, lv_args, &exc);
        CHECK(pre_res == nullptr && exc != nullptr, "unregistered lazy icall throws before registration");

        il2cpp::il2cpp_add_internal_call("UnityEngine.Debug::NativeLazy(System.Int32)",
                                         reinterpret_cast<Il2CppMethodPointer>(&lazy_icall_v1));
        exc = nullptr;
        Il2CppObject* la_res = il2cpp::il2cpp_runtime_invoke(lazy_a_m, nullptr, lv_args, &exc);
        CHECK(exc == nullptr && la_res != nullptr &&
                  *static_cast<int32_t*>(il2cpp::il2cpp_object_unbox(la_res)) == 15,
              "CallLazyIcallA(5) lazily resolves to lazy_icall_v1 (15)");

        // Overwrite registry entry before CallLazyIcallB ever runs: because both callsites share
        // the single _rad_icall_<id> slot, B takes the relaxed fast path and calls v1 (15), not v2 (495).
        il2cpp::il2cpp_add_internal_call("UnityEngine.Debug::NativeLazy(System.Int32)",
                                         reinterpret_cast<Il2CppMethodPointer>(&lazy_icall_v2));
        exc = nullptr;
        Il2CppObject* lb_res = il2cpp::il2cpp_runtime_invoke(lazy_b_m, nullptr, lv_args, &exc);
        CHECK(exc == nullptr && lb_res != nullptr &&
                  *static_cast<int32_t*>(il2cpp::il2cpp_object_unbox(lb_res)) == 15,
              "CallLazyIcallB(5) hits shared icall slot populated by CallLazyIcallA (15, not 495)");
        std::printf("Shared icall slot runtime checks OK\n");
    }

    // 5b. By-ref parameters: args[i] points at the caller's storage (IL2CPP's convention) and the writes come back.
    {
        const MethodInfo* ref_m = il2cpp::il2cpp_class_get_method_from_name(game_cls, "RefWrite", 3);
        CHECK(ref_m != nullptr, "found GameBehaviour.RefWrite(ref int, ref string, ref bool)");
        int32_t count = 10;
        Il2CppString* label = il2cpp::il2cpp_string_new("label");
        bool flag = false;
        void* ref_args[3] = {&count, &label, &flag};
        il2cpp::il2cpp_runtime_invoke(ref_m, nullptr, ref_args, &exc);
        std::string label_out;
        for (int32_t i = 0; label && i < il2cpp::il2cpp_string_length(label); ++i)
            label_out.push_back(static_cast<char>(il2cpp::il2cpp_string_chars(label)[i] & 0x7F));
        CHECK(exc == nullptr && count == 15 && flag && label_out == "label-written",
              "RefWrite wrote back through its by-ref int, string and bool");
    }

    // 5c. A method whose row has no invoker raises an ExecutionEngineException naming it, every call; no silent null.
    {
        const MethodInfo* none_m = il2cpp::il2cpp_class_get_method_from_name(game_cls, "NoInvoker", 1);
        CHECK(none_m != nullptr, "found GameBehaviour.NoInvoker(CultureInfo)");
        Il2CppClass* eee_cls = find_class_any("System", "ExecutionEngineException");
        CHECK(eee_cls != nullptr, "found System.ExecutionEngineException (rooted for the raise)");
        for (int call = 0; call < 2; ++call) {
            void* none_args[1] = {nullptr};
            exc = nullptr;
            Il2CppObject* r = il2cpp::il2cpp_runtime_invoke(none_m, nullptr, none_args, &exc);
            char none_buf[512] = {0};
            if (exc) il2cpp::il2cpp_format_exception(exc, none_buf, sizeof(none_buf));
            CHECK(r == nullptr && exc != nullptr && std::strstr(none_buf, "GameBehaviour::NoInvoker") != nullptr,
                  "a method without an invoker raises an exception naming it");
            CHECK(il2cpp::il2cpp_object_get_class(reinterpret_cast<Il2CppObject*>(exc)) == eee_cls,
                  "the exception is a System.ExecutionEngineException");
        }
        // The same from a thread the collector has never seen: the raise registers it before allocating.
        bool thread_ok = false;
        std::thread([&] {
            Il2CppException* thread_exc = nullptr;
            void* none_args[1] = {nullptr};
            il2cpp::il2cpp_runtime_invoke(none_m, nullptr, none_args, &thread_exc);
            char buf[512] = {0};
            if (thread_exc) il2cpp::il2cpp_format_exception(thread_exc, buf, sizeof(buf));
            thread_ok = thread_exc && std::strstr(buf, "GameBehaviour::NoInvoker") != nullptr &&
                        il2cpp::il2cpp_object_get_class(reinterpret_cast<Il2CppObject*>(thread_exc)) == eee_cls;
        }).join();
        CHECK(thread_ok, "the raise works on a thread not yet registered with the collector");
        exc = nullptr;
        // System.Object's constructor (a built-in type here, with no compiled body) runs as the no-op it is: the
        // engine reaches it looking up a serialized class's parameterless constructor.
        Il2CppClass* object_cls = find_class_any("System", "Object");
        const MethodInfo* object_ctor = object_cls ? il2cpp::il2cpp_class_get_method_from_name(object_cls, ".ctor", 0) : nullptr;
        CHECK(object_ctor != nullptr, "found System.Object::.ctor");
        il2cpp::il2cpp_runtime_invoke(object_ctor, inst, nullptr, &exc);
        CHECK(exc == nullptr && il2cpp::radical_method_invokable && il2cpp::radical_method_invokable(object_ctor) &&
                  !il2cpp::radical_method_invokable(none_m),
              "System.Object::.ctor runs as a no-op; radical_method_invokable tells it from NoInvoker");
    }

    // 5d. A value type's instance method: the receiver boxed (IL2CPP's convention) or a pointer to the unboxed value
    // (boxed for the call, the value copied back); either way the writes land in it and nothing past it.
    {
        Il2CppClass* counter_cls = find_class_any("RadicalBridgeTest", "Counter");
        const MethodInfo* add_m = counter_cls ? il2cpp::il2cpp_class_get_method_from_name(counter_cls, "Add", 1) : nullptr;
        CHECK(add_m != nullptr, "found RadicalBridgeTest.Counter.Add(ref int)");
        struct {
            int32_t total;
            int32_t guard;
        } unboxed{10, 100};
        int32_t delta = 3;
        void* add_args[1] = {&delta};
        exc = nullptr;
        il2cpp::il2cpp_runtime_invoke(add_m, &unboxed.total, add_args, &exc);
        CHECK(exc == nullptr && unboxed.total == 13 && unboxed.guard == 100 && delta == 4,
              "Counter.Add on an unboxed receiver: the value and the by-ref argument written, nothing past them");
        Il2CppObject* boxed_counter = il2cpp::il2cpp_value_box(counter_cls, &unboxed.total);
        delta = 2;
        il2cpp::il2cpp_runtime_invoke(add_m, boxed_counter, add_args, &exc);
        CHECK(exc == nullptr && *static_cast<int32_t*>(il2cpp::il2cpp_object_unbox(boxed_counter)) == 15 && delta == 3 &&
                  unboxed.total == 13,
              "Counter.Add on a boxed receiver writes the box");
    }

    // 6. Exception propagation through il2cpp_runtime_invoke & System.Exception._message layout.
    il2cpp::il2cpp_runtime_invoke(boom_m, inst, nullptr, &exc);
    CHECK(exc != nullptr, "ThrowBoom produced Il2CppException*");
    char exc_buf[256] = {0};
    il2cpp::il2cpp_format_exception(exc, exc_buf, sizeof(exc_buf));
    CHECK(std::strstr(exc_buf, "boom-from-managed") != nullptr, "il2cpp_format_exception contains message");

    Il2CppClass* exc_cls = find_class_any("System", "Exception");
    if (exc_cls) {
        FieldInfo* msg_f = il2cpp::il2cpp_class_get_field_from_name(exc_cls, "_message");
        if (msg_f) {
            CHECK(il2cpp::il2cpp_field_get_offset(msg_f) >= sizeof(void*), "System.Exception._message offset >= sizeof(void*)");
            Il2CppString* exc_msg_str = nullptr;
            il2cpp::il2cpp_field_get_value(reinterpret_cast<Il2CppObject*>(exc), msg_f, &exc_msg_str);
            CHECK(exc_msg_str != nullptr && il2cpp::il2cpp_string_length(exc_msg_str) > 0,
                  "System.Exception._message reads actual string without clobbering header");
        }
    }

    // 7. Strings, arrays (il2cpp_array_data_ptr), and strong + native-heap weak GCHandles.
    Il2CppString* s = il2cpp::il2cpp_string_new("RadicalAOT");
    CHECK(il2cpp::il2cpp_string_length(s) == 10, "il2cpp_string_length == 10");

    Il2CppGCHandle h = il2cpp::il2cpp_gchandle_new(inst, false);
    CHECK(h != nullptr, "il2cpp_gchandle_new non-null");
    CHECK(il2cpp::il2cpp_gchandle_get_target(h) == inst, "il2cpp_gchandle_get_target matches");
    il2cpp::il2cpp_gchandle_free(h);

    // Store a weak handle ONLY in native malloc'd memory (invisible to Boehm GC) and force GCs.
    auto* native_weak_slot = static_cast<Il2CppGCHandle*>(std::malloc(sizeof(Il2CppGCHandle)));
    CHECK(native_weak_slot != nullptr, "malloc native_weak_slot");
    *native_weak_slot = il2cpp::il2cpp_gchandle_new_weakref(inst, false);
    CHECK(*native_weak_slot != nullptr, "il2cpp_gchandle_new_weakref non-null");
    for (int i = 0; i < 4; ++i) il2cpp::il2cpp_gc_collect(0);
    CHECK(il2cpp::il2cpp_gchandle_get_target(*native_weak_slot) == inst,
          "native-only weak handle cell survives GC while target is rooted");
    il2cpp::il2cpp_gchandle_free(*native_weak_slot);
    std::free(native_weak_slot);

    Il2CppArray* arr = il2cpp::il2cpp_array_new(game_cls, 4);
    CHECK(arr != nullptr && il2cpp::il2cpp_array_length(arr) == 4, "il2cpp_array_new length == 4");
    auto** elems = static_cast<Il2CppObject**>(il2cpp::il2cpp_array_data_ptr(arr));
    CHECK(elems != nullptr, "il2cpp_array_data_ptr non-null");
    il2cpp::il2cpp_gc_wbarrier_set_field(reinterpret_cast<Il2CppObject*>(arr),
                                         reinterpret_cast<void**>(&elems[2]), inst);
    CHECK(elems[2] == inst, "array element write barrier round-trip");

    // 8. Class metadata: [Serializable] flags, enums (enum_basetype + value_size + field round-trip).
    Il2CppClass* stats_cls = find_class_any("RadicalBridgeTest", "SerializedStats");
    CHECK(stats_cls != nullptr, "found RadicalBridgeTest.SerializedStats");
    CHECK((il2cpp::il2cpp_class_get_flags(stats_cls) & 0x2000) != 0,
          "SerializedStats carries TypeAttributes.Serializable (0x2000)");

    Il2CppClass* dmg_enum = find_class_any("RadicalBridgeTest", "DamageKind");
    Il2CppClass* small_enum = find_class_any("RadicalBridgeTest", "SmallFlag");
    CHECK(dmg_enum != nullptr && small_enum != nullptr, "found DamageKind and SmallFlag enums");
    CHECK(il2cpp::il2cpp_class_is_enum(dmg_enum) && il2cpp::il2cpp_class_is_enum(small_enum), "enums report is_enum");
    CHECK(il2cpp::il2cpp_type_get_type(il2cpp::il2cpp_class_get_type(dmg_enum)) == 0x11,
          "DamageKind byval_type reports IL2CPP_TYPE_VALUETYPE (0x11)");
    CHECK(il2cpp::il2cpp_type_get_type(il2cpp::il2cpp_class_get_type(small_enum)) == 0x11,
          "SmallFlag byval_type reports IL2CPP_TYPE_VALUETYPE (0x11)");
    const Il2CppType* dmg_base = il2cpp::il2cpp_class_enum_basetype(dmg_enum);
    const Il2CppType* small_base = il2cpp::il2cpp_class_enum_basetype(small_enum);
    CHECK(dmg_base != nullptr && il2cpp::il2cpp_type_get_type(dmg_base) == 0x08, "DamageKind base is Int32 (0x08)");
    CHECK(small_base != nullptr && il2cpp::il2cpp_type_get_type(small_base) == 0x05, "SmallFlag base is Byte (0x05)");
    CHECK(il2cpp::il2cpp_class_value_size(dmg_enum, nullptr) == 4, "DamageKind value_size == 4");
    CHECK(il2cpp::il2cpp_class_value_size(small_enum, nullptr) == 1, "SmallFlag value_size == 1");

    FieldInfo* dmg_f = il2cpp::il2cpp_class_get_field_from_name(game_cls, "damageKind");
    FieldInfo* small_f = il2cpp::il2cpp_class_get_field_from_name(game_cls, "smallFlag");
    CHECK(dmg_f != nullptr && small_f != nullptr, "found damageKind and smallFlag fields");
    int32_t dmg_set = 7;
    uint8_t small_set = 42;
    il2cpp::il2cpp_field_set_value(inst, dmg_f, &dmg_set);
    il2cpp::il2cpp_field_set_value(inst, small_f, &small_set);
    int32_t dmg_got = 0;
    uint8_t small_got = 0;
    il2cpp::il2cpp_field_get_value(inst, dmg_f, &dmg_got);
    il2cpp::il2cpp_field_get_value(inst, small_f, &small_got);
    CHECK(dmg_got == 7 && small_got == 42, "enum field get/set round-trip");

    // 8b. Serialized List<int> field metadata (managed_fields.cpp contract: GENERICINST, List`1, _items, _size, .ctor).
    FieldInfo* scores_f = il2cpp::il2cpp_class_get_field_from_name(game_cls, "scores");
    CHECK(scores_f != nullptr, "found GameBehaviour.scores (List<int>)");
    const Il2CppType* scores_ty = il2cpp::il2cpp_field_get_type(scores_f);
    CHECK(scores_ty != nullptr && il2cpp::il2cpp_type_get_type(scores_ty) == 0x15,
          "List<int> field type reports IL2CPP_TYPE_GENERICINST (0x15)");
    Il2CppClass* list_cls = il2cpp::il2cpp_class_from_type(scores_ty);
    CHECK(list_cls != nullptr, "resolved List<int> Il2CppClass");
    CHECK(il2cpp::il2cpp_type_get_type(il2cpp::il2cpp_class_get_type(list_cls)) == 0x15,
          "List<int> class byval_type reports IL2CPP_TYPE_GENERICINST (0x15)");
    CHECK(std::strcmp(il2cpp::il2cpp_class_get_namespace(list_cls), "System.Collections.Generic") == 0,
          "List<int> namespace is System.Collections.Generic");
    CHECK(std::strcmp(il2cpp::il2cpp_class_get_name(list_cls), "List`1") == 0,
          "List<int> managed name is List`1");
    FieldInfo* items_f = il2cpp::il2cpp_class_get_field_from_name(list_cls, "_items");
    FieldInfo* size_f = il2cpp::il2cpp_class_get_field_from_name(list_cls, "_size");
    CHECK(items_f != nullptr && size_f != nullptr, "List<int> exposes _items and _size");
    CHECK(il2cpp::il2cpp_field_get_offset(items_f) >= sizeof(void*) &&
              il2cpp::il2cpp_field_get_offset(size_f) >= sizeof(void*),
          "List<int> _items and _size offsets past object header");
    Il2CppClass* items_arr_cls = il2cpp::il2cpp_class_from_type(il2cpp::il2cpp_field_get_type(items_f));
    Il2CppClass* list_elem_cls = items_arr_cls ? il2cpp::il2cpp_class_get_element_class(items_arr_cls) : nullptr;
    CHECK(list_elem_cls != nullptr &&
              il2cpp::il2cpp_type_get_type(il2cpp::il2cpp_class_get_type(list_elem_cls)) == 0x08,
          "List<int>._items element class is System.Int32");
    const MethodInfo* list_ctor = il2cpp::il2cpp_class_get_method_from_name(list_cls, ".ctor", 0);
    CHECK(list_ctor != nullptr, "List<int> exposes 0-arg .ctor");
    Il2CppObject* list_obj = il2cpp::il2cpp_object_new(list_cls);
    CHECK(list_obj != nullptr, "il2cpp_object_new(List<int>)");
    il2cpp::il2cpp_runtime_invoke(list_ctor, list_obj, nullptr, &exc);
    CHECK(exc == nullptr, "List<int>..ctor() succeeded");

    // 8c. Inherited List<long> declared on an abstract [Serializable] base class, accessed via ICollection<long>.
    Il2CppClass* derived_cls = find_class_any("RadicalBridgeTest", "DerivedSerializedData");
    CHECK(derived_cls != nullptr, "found DerivedSerializedData");
    FieldInfo* inh_list_f = il2cpp::il2cpp_class_get_field_from_name(derived_cls, "inheritedValues");
    CHECK(inh_list_f != nullptr, "found inherited List<long> field on abstract BaseSerializedData");
    Il2CppClass* inh_list_cls = il2cpp::il2cpp_class_from_type(il2cpp::il2cpp_field_get_type(inh_list_f));
    CHECK(inh_list_cls != nullptr && std::strcmp(il2cpp::il2cpp_class_get_name(inh_list_cls), "List`1") == 0,
          "inherited List<long> class metadata preserved");
    const MethodInfo* inh_list_ctor = il2cpp::il2cpp_class_get_method_from_name(inh_list_cls, ".ctor", 0);
    CHECK(inh_list_ctor != nullptr, "inherited List<long> exposes 0-arg .ctor");
    Il2CppObject* derived_obj = il2cpp::il2cpp_object_new(derived_cls);
    Il2CppObject* inh_list_obj = il2cpp::il2cpp_object_new(inh_list_cls);
    CHECK(derived_obj != nullptr && inh_list_obj != nullptr, "allocated DerivedSerializedData and List<long>");
    il2cpp::il2cpp_runtime_invoke(inh_list_ctor, inh_list_obj, nullptr, &exc);
    CHECK(exc == nullptr, "inherited List<long>..ctor() succeeded");
    il2cpp::il2cpp_field_set_value(derived_obj, inh_list_f, inh_list_obj);
    FieldInfo* derived_f = il2cpp::il2cpp_class_get_field_from_name(game_cls, "derivedData");
    CHECK(derived_f != nullptr, "found GameBehaviour.derivedData");
    il2cpp::il2cpp_field_set_value(inst, derived_f, derived_obj);
    const MethodInfo* count_inh_m = il2cpp::il2cpp_class_get_method_from_name(game_cls, "CountInheritedViaInterface", 0);
    CHECK(count_inh_m != nullptr, "found CountInheritedViaInterface");
    Il2CppObject* cnt_box = il2cpp::il2cpp_runtime_invoke(count_inh_m, inst, nullptr, &exc);
    CHECK(exc == nullptr && cnt_box != nullptr, "ICollection<long> dispatch on inherited List<long> succeeded");
    CHECK(*static_cast<int32_t*>(il2cpp::il2cpp_object_unbox(cnt_box)) == 1, "ICollection<long>.Count == 1");

    // 8d. Primitive arrays and lists in a serialized class (managed_fields.cpp contract: an SZARRAY or
    // List`1 whose element class is the built-in primitive, in CoreLib, not a by-name placeholder).
    Il2CppClass* prim_cls = find_class_any("RadicalBridgeTest", "PrimitiveArrays");
    CHECK(prim_cls != nullptr, "found RadicalBridgeTest.PrimitiveArrays");
    struct PrimField { const char* field; bool list; int elem_type; const char* elem_name; };
    const PrimField prim_fields[] = {
        {"flags", false, 0x05, "Byte"},    {"ints", false, 0x08, "Int32"},     {"floats", false, 0x0c, "Single"},
        {"bools", false, 0x02, "Boolean"}, {"intList", true, 0x08, "Int32"}, {"floatList", true, 0x0c, "Single"},
        {"sbytes", false, 0x04, "SByte"},  {"chars", false, 0x03, "Char"},     {"shorts", false, 0x06, "Int16"},
        {"ushorts", false, 0x07, "UInt16"}, {"uints", false, 0x09, "UInt32"},  {"longs", false, 0x0a, "Int64"},
        {"ulongs", false, 0x0b, "UInt64"}, {"doubles", false, 0x0d, "Double"}, {"ushortList", true, 0x07, "UInt16"},
        {"touch", false, 0x0e, "String"},
    };
    for (const PrimField& pf : prim_fields) {
        std::string what = std::string("PrimitiveArrays.") + pf.field;
        FieldInfo* f = il2cpp::il2cpp_class_get_field_from_name(prim_cls, pf.field);
        CHECK(f != nullptr, ("found " + what).c_str());
        const Il2CppType* fty = il2cpp::il2cpp_field_get_type(f);
        Il2CppClass* fk = il2cpp::il2cpp_class_from_type(fty);
        CHECK(fk != nullptr, (what + " resolves to a class").c_str());
        Il2CppClass* arr = fk;
        if (pf.list) {
            CHECK(il2cpp::il2cpp_type_get_type(fty) == 0x15 &&
                      std::strcmp(il2cpp::il2cpp_class_get_name(fk), "List`1") == 0,
                  (what + " is a List`1 (GENERICINST)").c_str());
            FieldInfo* items = il2cpp::il2cpp_class_get_field_from_name(fk, "_items");
            CHECK(items != nullptr, (what + " exposes _items").c_str());
            arr = il2cpp::il2cpp_class_from_type(il2cpp::il2cpp_field_get_type(items));
        } else {
            CHECK(il2cpp::il2cpp_type_get_type(fty) == 0x1d, (what + " type is SZARRAY (0x1d)").c_str());
        }
        CHECK(arr != nullptr && il2cpp::il2cpp_type_get_type(il2cpp::il2cpp_class_get_type(arr)) == 0x1d,
              (what + " array class is SZARRAY (0x1d)").c_str());
        Il2CppClass* ek = il2cpp::il2cpp_class_get_element_class(arr);
        CHECK(ek != nullptr, (what + " has an element class").c_str());
        CHECK(il2cpp::il2cpp_type_get_type(il2cpp::il2cpp_class_get_type(ek)) == pf.elem_type,
              (what + " element class has the primitive's type enum").c_str());
        CHECK(il2cpp::il2cpp_class_get_image(ek) != nullptr, (what + " element class belongs to an image").c_str());
        CHECK(ek == find_class_any("System", pf.elem_name),
              (what + " element class is the one il2cpp_class_from_name finds").c_str());
        if (pf.elem_type != 0x0e) {
            CHECK(il2cpp::il2cpp_class_is_valuetype(ek), (what + " element class is a value type").c_str());
        }
    }

    // A CoreLib enum Unity serializes resolves to a real enum class (a placeholder would be skipped).
    for (const char* ef : {"day", "searchOption"}) {
        std::string what = std::string("PrimitiveArrays.") + ef;
        FieldInfo* f = il2cpp::il2cpp_class_get_field_from_name(prim_cls, ef);
        CHECK(f != nullptr, ("found " + what).c_str());
        Il2CppClass* fk = il2cpp::il2cpp_class_from_type(il2cpp::il2cpp_field_get_type(f));
        CHECK(fk != nullptr && il2cpp::il2cpp_class_is_enum(fk) && il2cpp::il2cpp_class_get_image(fk) != nullptr,
              (what + " resolves to a real enum class").c_str());
    }

    // 8b. Globalization: ToTitleCase (.NET's word walk) and DefaultThreadCurrentCulture.
    const MethodInfo* glob_m = il2cpp::il2cpp_class_get_method_from_name(game_cls, "GlobalizationProbe", 0);
    CHECK(glob_m != nullptr, "found GlobalizationProbe");
    il2cpp::il2cpp_runtime_invoke(glob_m, inst, nullptr, &exc);
    CHECK(exc == nullptr, "GlobalizationProbe threw no exception");
    CHECK(g_last_report == "Hello World|O'neill|USA Today|Hello World|Rock'n'roll|123Abc DEF|A-B C_D|Don't STOP|"
          "<D801><DC00>|A<D801><DC28>b|Hello<D83D><DE00>World|<D840><DC00>hello|nre|nre|nre|null|[]|de-DE|null",
          ("GlobalizationProbe matches .NET: " + g_last_report).c_str());

    // 8c. System.IO.Path over mixed '\' and '/' with "ux0:" and "C:" prefixes. The expected
    // string is real .NET 11 on Windows running the same PathProbeWith cases.
    const MethodInfo* path_m = il2cpp::il2cpp_class_get_method_from_name(game_cls, "PathProbe", 0);
    CHECK(path_m != nullptr, "found PathProbe");
    il2cpp::il2cpp_runtime_invoke(path_m, inst, nullptr, &exc);
    CHECK(exc == nullptr, "PathProbe threw no exception");
    CHECK(g_last_report ==
              "slot0.sav|slot0.sav||ux0:save.dat|save.dat|ux0:data\\radical|rubbench-saves|a\\b|\\a|ux0:||||.sav||"
              "slot0|c|ux0:x|ux0:data/radical\\slot0.sav|ux0:data\\x|\\b|a/b|a\\ux0:data/x|ux0:\\data|"
              "ux0:data\\radical\\saves\\slot0.sav|T|T|F|F"
              "#"
              "slot0.sav|slot0.sav||save.dat|save.dat|C:data\\radical|rubbench-saves|a\\b|\\a|C:\\|C:|<null>||.sav||"
              "slot0|c|x|C:data/radical\\slot0.sav|C:data\\x|\\b|a/b|C:data/x|C:\\data|"
              "C:data\\radical\\saves\\slot0.sav|T|T|T|F",
          ("PathProbe matches .NET: " + g_last_report).c_str());

    // 8d. Deterministic Unity Mono/IL2CPP String.GetHashCode() (GetLegacyNonRandomizedHashCode):
    // exact 0x0DE38942 for "ContentCatalogData", empty/single/even/odd/non-ASCII vectors, virtual
    // object dispatch, StringComparer.Ordinal, Dictionary lookups, and native il2cpp_string_new round-trip.
    {
        const MethodInfo* sh_probe = il2cpp::il2cpp_class_get_method_from_name(game_cls, "StringHashCodeProbe", 0);
        const MethodInfo* hash_str_m = il2cpp::il2cpp_class_get_method_from_name(game_cls, "HashOfString", 1);
        const MethodInfo* hash_obj_m = il2cpp::il2cpp_class_get_method_from_name(game_cls, "HashOfObject", 1);
        CHECK(sh_probe != nullptr && hash_str_m != nullptr && hash_obj_m != nullptr,
              "found StringHashCodeProbe, HashOfString, HashOfObject");
        exc = nullptr;
        Il2CppObject* sh_box = il2cpp::il2cpp_runtime_invoke(sh_probe, nullptr, nullptr, &exc);
        if (exc != nullptr) {
            char sh_buf[512] = {0};
            il2cpp::il2cpp_format_exception(exc, sh_buf, sizeof(sh_buf));
            std::fprintf(stderr, "StringHashCodeProbe threw: %s\n", sh_buf);
        }
        CHECK(exc == nullptr && sh_box != nullptr, "StringHashCodeProbe threw no exception");
        int32_t sh_rc = *static_cast<int32_t*>(il2cpp::il2cpp_object_unbox(sh_box));
        if (sh_rc != 0) std::fprintf(stderr, "StringHashCodeProbe failed at check code %d\n", sh_rc);
        CHECK(sh_rc == 0, "StringHashCodeProbe returned 0");

        Il2CppString* native_cat = il2cpp::il2cpp_string_new("ContentCatalogData");
        void* h_args[1] = {native_cat};
        Il2CppObject* h_str_box = il2cpp::il2cpp_runtime_invoke(hash_str_m, nullptr, h_args, &exc);
        CHECK(exc == nullptr && h_str_box != nullptr, "HashOfString(il2cpp_string_new) succeeded");
        CHECK(*static_cast<int32_t*>(il2cpp::il2cpp_object_unbox(h_str_box)) == 0x0DE38942,
              "HashOfString(\"ContentCatalogData\") == 0x0DE38942");

        Il2CppObject* h_obj_box = il2cpp::il2cpp_runtime_invoke(hash_obj_m, nullptr, h_args, &exc);
        CHECK(exc == nullptr && h_obj_box != nullptr, "HashOfObject(il2cpp_string_new) succeeded");
        CHECK(*static_cast<int32_t*>(il2cpp::il2cpp_object_unbox(h_obj_box)) == 0x0DE38942,
              "HashOfObject(\"ContentCatalogData\") == 0x0DE38942");
        std::printf("Unity String.GetHashCode() parity checks OK\n");
    }

    // 8e. Assembly.GetType / Assembly.CreateInstance / Activator.CreateInstance(asm, type)
    // through facade type forwarders (mscorlib -> System.Private.CoreLib) and strict scoping.
    {
        const MethodInfo* fwd_probe =
            il2cpp::il2cpp_class_get_method_from_name(game_cls, "AssemblyGetTypeForwardersProbe", 0);
        CHECK(fwd_probe != nullptr, "found AssemblyGetTypeForwardersProbe");
        exc = nullptr;
        Il2CppObject* fwd_box = il2cpp::il2cpp_runtime_invoke(fwd_probe, nullptr, nullptr, &exc);
        if (exc != nullptr) {
            char fwd_buf[512] = {0};
            il2cpp::il2cpp_format_exception(exc, fwd_buf, sizeof(fwd_buf));
            std::fprintf(stderr, "AssemblyGetTypeForwardersProbe threw: %s\n", fwd_buf);
        }
        CHECK(exc == nullptr && fwd_box != nullptr, "AssemblyGetTypeForwardersProbe threw no exception");
        int32_t fwd_rc = *static_cast<int32_t*>(il2cpp::il2cpp_object_unbox(fwd_box));
        if (fwd_rc != 0) std::fprintf(stderr, "AssemblyGetTypeForwardersProbe failed at check code %d\n", fwd_rc);
        CHECK(fwd_rc == 0, "AssemblyGetTypeForwardersProbe returned 0");
        std::printf("Assembly.GetType forwarder & scoping checks OK\n");
    }

    // 8f. Re-entrant CompleteMembers vtable regression (preserved derived generic specialization
    //     queued in _pendingSpecializations while base generic class is completing members/vtable).
    {
        const MethodInfo* rv_probe =
            il2cpp::il2cpp_class_get_method_from_name(game_cls, "ReentrantVtableProbe", 0);
        CHECK(rv_probe != nullptr, "found ReentrantVtableProbe");
        exc = nullptr;
        Il2CppObject* rv_box = il2cpp::il2cpp_runtime_invoke(rv_probe, nullptr, nullptr, &exc);
        if (exc != nullptr) {
            char rv_buf[512] = {0};
            il2cpp::il2cpp_format_exception(exc, rv_buf, sizeof(rv_buf));
            std::fprintf(stderr, "ReentrantVtableProbe threw: %s\n", rv_buf);
        }
        CHECK(exc == nullptr && rv_box != nullptr, "ReentrantVtableProbe threw no exception");
        int32_t rv_rc = *static_cast<int32_t*>(il2cpp::il2cpp_object_unbox(rv_box));
        if (rv_rc != 0) std::fprintf(stderr, "ReentrantVtableProbe failed at check code %d\n", rv_rc);
        CHECK(rv_rc == 0, "ReentrantVtableProbe returned 0");

        Il2CppClass* cov_cls = find_class_any("RadicalCovariantTest", "CovProbe");
        CHECK(cov_cls != nullptr, "found RadicalCovariantTest.CovProbe");
        const MethodInfo* cov_run = il2cpp::il2cpp_class_get_method_from_name(cov_cls, "Run", 0);
        CHECK(cov_run != nullptr, "found CovProbe.Run");
        exc = nullptr;
        Il2CppObject* cov_box = il2cpp::il2cpp_runtime_invoke(cov_run, nullptr, nullptr, &exc);
        if (exc != nullptr) {
            char cov_buf[512] = {0};
            il2cpp::il2cpp_format_exception(exc, cov_buf, sizeof(cov_buf));
            std::fprintf(stderr, "CovProbe.Run threw: %s\n", cov_buf);
        }
        CHECK(exc == nullptr && cov_box != nullptr, "CovProbe.Run threw no exception");
        int32_t cov_rc = *static_cast<int32_t*>(il2cpp::il2cpp_object_unbox(cov_box));
        if (cov_rc != 0) std::fprintf(stderr, "CovProbe.Run failed at check code %d\n", cov_rc);
        CHECK(cov_rc == 0, "CovProbe.Run returned 0");
        std::printf("Reentrant + covariant-override vtable regression checks OK\n");
    }

    // 9. Static fields and [ThreadStatic] fields via il2cpp_field_static_get_value.
    FieldInfo* seed_f = il2cpp::il2cpp_class_get_field_from_name(game_cls, "StaticSeed");
    FieldInfo* tag_f = il2cpp::il2cpp_class_get_field_from_name(game_cls, "StaticTag");
    FieldInfo* tc_f = il2cpp::il2cpp_class_get_field_from_name(game_cls, "ThreadCounter");
    FieldInfo* tl_f = il2cpp::il2cpp_class_get_field_from_name(game_cls, "ThreadLabel");
    CHECK(seed_f != nullptr && tag_f != nullptr && tc_f != nullptr && tl_f != nullptr, "found static & ThreadStatic fields");
    int32_t seed_val = 0;
    il2cpp::il2cpp_field_static_get_value(seed_f, &seed_val);
    CHECK(seed_val == 777, "il2cpp_field_static_get_value(StaticSeed) == 777");
    Il2CppString* tag_val = nullptr;
    il2cpp::il2cpp_field_static_get_value(tag_f, &tag_val);
    CHECK(tag_val != nullptr && il2cpp::il2cpp_string_length(tag_val) == 13, "il2cpp_field_static_get_value(StaticTag)");

    // 10. Multi-argument boxed invocation with GC pressure inside managed callee.
    const MethodInfo* multi_m = il2cpp::il2cpp_class_get_method_from_name(game_cls, "MultiBoxedSum", 6);
    CHECK(multi_m != nullptr, "found MultiBoxedSum");
    int32_t ma = 10, mb = 20, md = 40, mk = 7;
    int64_t mc = 30;
    uint8_t mf = 42;
    void* multi_args[6] = {&ma, &mb, &mc, &md, &mk, &mf};
    for (int iter = 0; iter < 8; ++iter) {
        Il2CppObject* sum_box = il2cpp::il2cpp_runtime_invoke(multi_m, inst, multi_args, &exc);
        CHECK(exc == nullptr && sum_box != nullptr, "MultiBoxedSum succeeded across GC");
        int32_t sum_val = *static_cast<int32_t*>(il2cpp::il2cpp_object_unbox(sum_box));
        CHECK(sum_val == 149, "MultiBoxedSum == 149");
    }

    // 11. Foreign thread attach / ThreadStatic / GC / detach / exit lifecycle.
    const MethodInfo* set_ts_m = il2cpp::il2cpp_class_get_method_from_name(game_cls, "SetThreadStatics", 2);
    CHECK(set_ts_m != nullptr, "found SetThreadStatics");
    bool thread_ok = true;
    for (int ti = 0; ti < 3; ++ti) {
        std::thread worker([&]() {
            Il2CppThread* th = il2cpp::il2cpp_thread_attach(il2cpp::il2cpp_domain_get());
            if (!th) { thread_ok = false; return; }
            int32_t c_in = 100 + ti;
            Il2CppString* l_in = il2cpp::il2cpp_string_new("worker");
            void* ts_args[2] = {&c_in, l_in};
            Il2CppException* t_exc = nullptr;
            il2cpp::il2cpp_runtime_invoke(set_ts_m, inst, ts_args, &t_exc);
            int32_t c_out = 0;
            Il2CppString* l_out = nullptr;
            il2cpp::il2cpp_field_static_get_value(tc_f, &c_out);
            il2cpp::il2cpp_field_static_get_value(tl_f, &l_out);
            il2cpp::il2cpp_gc_collect(0);
            if (t_exc != nullptr || c_out != c_in || !l_out || il2cpp::il2cpp_string_length(l_out) != 6) {
                thread_ok = false;
            }
            il2cpp::il2cpp_thread_detach(th);
            // Reattach on the SAME OS thread: both scalar and GC-rooted [ThreadStatic] must be reset to default(T).
            Il2CppThread* th2 = il2cpp::il2cpp_thread_attach(il2cpp::il2cpp_domain_get());
            int32_t c_after_detach = -1;
            Il2CppString* l_after_detach = l_out;
            il2cpp::il2cpp_field_static_get_value(tc_f, &c_after_detach);
            il2cpp::il2cpp_field_static_get_value(tl_f, &l_after_detach);
            if (!th2 || c_after_detach != 0 || l_after_detach != nullptr) {
                thread_ok = false;
            }
            il2cpp::il2cpp_thread_detach(th2);
        });
        worker.join();
    }
    CHECK(thread_ok, "foreign thread attach/ThreadStatic/GC/detach succeeded");
    // Main thread's ThreadCounter must remain 0 (isolated from worker threads).
    int32_t main_tc = -1;
    il2cpp::il2cpp_field_static_get_value(tc_f, &main_tc);
    CHECK(main_tc == 0, "main thread ThreadCounter remains 0");
    il2cpp::il2cpp_gc_collect(0);

    // 12. Clean-room MS-NRBF BinaryFormatter round-trip (FileStream + MemoryStream + errors).
    if (argc >= 3) {
        const MethodInfo* bf_m = il2cpp::il2cpp_class_get_method_from_name(game_cls, "VerifyBinaryFormatter", 1);
        CHECK(bf_m != nullptr, "found VerifyBinaryFormatter");
        Il2CppString* path_str = il2cpp::il2cpp_string_new(argv[2]);
        void* bf_args[1] = {path_str};
        Il2CppException* bf_exc = nullptr;
        Il2CppObject* bf_box = il2cpp::il2cpp_runtime_invoke(bf_m, inst, bf_args, &bf_exc);
        if (bf_exc != nullptr) {
            char bf_exc_buf[512] = {0};
            il2cpp::il2cpp_format_exception(bf_exc, bf_exc_buf, sizeof(bf_exc_buf));
            std::fprintf(stderr, "VerifyBinaryFormatter threw: %s\n", bf_exc_buf);
        }
        CHECK(bf_exc == nullptr && bf_box != nullptr, "VerifyBinaryFormatter threw no exception");
        int32_t bf_rc = *static_cast<int32_t*>(il2cpp::il2cpp_object_unbox(bf_box));
        if (bf_rc != 0) {
            std::fprintf(stderr, "VerifyBinaryFormatter failed at check code %d\n", bf_rc);
        }
        CHECK(bf_rc == 0, "VerifyBinaryFormatter returned 0");
    }

    // 13. Optional: deserialize an external MS-NRBF file (e.g. produced by stock .NET Framework).
    if (argc >= 4) {
        const MethodInfo* ext_m = il2cpp::il2cpp_class_get_method_from_name(game_cls, "VerifyReadExternalSave", 1);
        CHECK(ext_m != nullptr, "found VerifyReadExternalSave");
        Il2CppString* ext_path = il2cpp::il2cpp_string_new(argv[3]);
        void* ext_args[1] = {ext_path};
        Il2CppException* ext_exc = nullptr;
        Il2CppObject* ext_box = il2cpp::il2cpp_runtime_invoke(ext_m, inst, ext_args, &ext_exc);
        if (ext_exc != nullptr) {
            char ext_exc_buf[512] = {0};
            il2cpp::il2cpp_format_exception(ext_exc, ext_exc_buf, sizeof(ext_exc_buf));
            std::fprintf(stderr, "VerifyReadExternalSave threw: %s\n", ext_exc_buf);
        }
        CHECK(ext_exc == nullptr && ext_box != nullptr, "VerifyReadExternalSave threw no exception");
        int32_t ext_rc = *static_cast<int32_t*>(il2cpp::il2cpp_object_unbox(ext_box));
        if (ext_rc != 0) {
            std::fprintf(stderr, "VerifyReadExternalSave failed at check code %d\n", ext_rc);
        }
        CHECK(ext_rc == 0, "VerifyReadExternalSave returned 0");
    }

    // 14. The GC (incremental on dn2cpp builds): a struct holding references stored through il2cpp_field_set_value,
    // the runtime's reference-moving helpers under collections (test_dn2cpp_bridge.py runs this with the
    // missed-barrier check on), and finalizers run after an incremental slice finishes a collection, with no
    // allocation to dispatch them.
    {
        CHECK(il2cpp::il2cpp_gc_is_incremental && il2cpp::il2cpp_gc_is_incremental(), "the GC is incremental");
        FieldInfo* pair_f = il2cpp::il2cpp_class_get_field_from_name(game_cls, "pairField");
        CHECK(pair_f != nullptr, "found GameBehaviour.pairField");
        struct { Il2CppString* a; Il2CppString* b; } pair = {il2cpp::il2cpp_string_new("pair-a"),
                                                              il2cpp::il2cpp_string_new("pair-b")};
        il2cpp::il2cpp_field_set_value(inst, pair_f, &pair);
        pair = {nullptr, nullptr};

        const MethodInfo* stress_m = il2cpp::il2cpp_class_get_method_from_name(game_cls, "GcStressRound", 1);
        CHECK(stress_m != nullptr, "found GcStressRound");
        Il2CppException* stress_exc = nullptr;
        for (int32_t round = 0; round < 40; round++) {
            void* stress_args[1] = {&round};
            Il2CppObject* stress_box = il2cpp::il2cpp_runtime_invoke(stress_m, inst, stress_args, &stress_exc);
            if (stress_exc != nullptr) {
                char buf[512] = {0};
                il2cpp::il2cpp_format_exception(stress_exc, buf, sizeof(buf));
                std::fprintf(stderr, "GcStressRound %d threw: %s\n", round, buf);
            }
            CHECK(stress_exc == nullptr && stress_box != nullptr, "GcStressRound threw no exception");
            int32_t stress_rc = *static_cast<int32_t*>(il2cpp::il2cpp_object_unbox(stress_box));
            if (stress_rc != 0) std::fprintf(stderr, "GcStressRound %d failed at check %d\n", round, stress_rc);
            CHECK(stress_rc == 0, "GcStressRound returned 0");
            // Whole incremental collections between rounds: this round's arrays end up marked.
            for (int cycle = 0; cycle < 2; cycle++) {
                il2cpp::il2cpp_gc_start_incremental_collection();
                for (int step = 0; step < 100000 && il2cpp::il2cpp_gc_collect_a_little() != 0; step++) {}
            }
        }

        il2cpp::il2cpp_field_get_value(inst, pair_f, &pair);
        auto ascii = [](Il2CppString* str) {
            std::string out;
            if (!str) return out;
            const Il2CppChar* c = il2cpp::il2cpp_string_chars(str);
            for (int32_t k = 0, n = il2cpp::il2cpp_string_length(str); k < n; ++k) out.push_back(char(c[k] & 0x7F));
            return out;
        };
        CHECK(ascii(pair.a) == "pair-a" && ascii(pair.b) == "pair-b", "pairField's references survived the collections");

        const MethodInfo* fin_m = il2cpp::il2cpp_class_get_method_from_name(game_cls, "MakeFinalizables", 1);
        FieldInfo* fin_f = il2cpp::il2cpp_class_get_field_from_name(game_cls, "FinalizedCount");
        CHECK(fin_m != nullptr && fin_f != nullptr, "found MakeFinalizables and FinalizedCount");
        int32_t made = 200;
        void* fin_args[1] = {&made};
        il2cpp::il2cpp_runtime_invoke(fin_m, nullptr, fin_args, &stress_exc);
        CHECK(stress_exc == nullptr, "MakeFinalizables threw no exception");
        int32_t finalized = 0;
        // Whole incremental collections, through the slices alone; then wait without allocating anything.
        for (int cycle = 0; cycle < 3; cycle++) {
            il2cpp::il2cpp_gc_start_incremental_collection();
            for (int step = 0; step < 100000 && il2cpp::il2cpp_gc_collect_a_little() != 0; step++) {}
        }
        for (int wait = 0; wait < 200 && finalized < made / 2; wait++) {
            Sleep(10);
            il2cpp::il2cpp_field_static_get_value(fin_f, &finalized);
        }
        std::printf("finalizers run after incremental slices: %d of %d\n", finalized, made);
        CHECK(finalized >= made / 2, "finalizers ran after the slices, with no allocation to dispatch them");
    }

    // 15. Direct unboxed bool0 / obj0 hooks (coroutines MoveNext / get_Current), zero System.Boolean boxing,
    //     exception propagation, boxed struct enumerator fallback, compiler-generated yield iterator, and lazy .cctor.
    {
        CHECK(il2cpp::radical_method_direct_void0 != nullptr && il2cpp::radical_invoke_direct_void0 != nullptr,
              "direct_void0 hooks exported");
        CHECK(il2cpp::radical_method_direct_bool0 != nullptr && il2cpp::radical_invoke_direct_bool0 != nullptr,
              "direct_bool0 hooks exported");
        CHECK(il2cpp::radical_method_direct_obj0 != nullptr && il2cpp::radical_invoke_direct_obj0 != nullptr,
              "direct_obj0 hooks exported");

        auto str_ascii = [](Il2CppObject* obj) {
            std::string out;
            if (!obj) return out;
            auto* st = reinterpret_cast<Il2CppString*>(obj);
            const Il2CppChar* c = il2cpp::il2cpp_string_chars(st);
            for (int32_t k = 0, n = il2cpp::il2cpp_string_length(st); k < n; ++k) out.push_back(char(c[k] & 0x7F));
            return out;
        };

        // Cross-kind isolation: void0 must not match bool0/obj0, bool0 must not match void0/obj0, obj0 must not match void0/bool0.
        Il2CppClass* dprobe_cls = find_class_any("RadicalBridgeTest", "DirectCoroutineProbe");
        CHECK(dprobe_cls != nullptr, "found DirectCoroutineProbe");
        const MethodInfo* dp_move = il2cpp::il2cpp_class_get_method_from_name(dprobe_cls, "MoveNext", 0);
        const MethodInfo* dp_curr = il2cpp::il2cpp_class_get_method_from_name(dprobe_cls, "get_Current", 0);
        CHECK(dp_move != nullptr && dp_curr != nullptr, "found DirectCoroutineProbe.MoveNext and get_Current");

        void* dp_move_fn = il2cpp::radical_method_direct_bool0(dp_move);
        void* dp_curr_fn = il2cpp::radical_method_direct_obj0(dp_curr);
        CHECK(dp_move_fn != nullptr, "DirectCoroutineProbe.MoveNext resolves via radical_method_direct_bool0");
        CHECK(dp_curr_fn != nullptr, "DirectCoroutineProbe.get_Current resolves via radical_method_direct_obj0");
        CHECK(il2cpp::radical_method_direct_void0(dp_move) == nullptr &&
                  il2cpp::radical_method_direct_obj0(dp_move) == nullptr,
              "bool0 method does not match direct_void0 or direct_obj0");
        CHECK(il2cpp::radical_method_direct_void0(dp_curr) == nullptr &&
                  il2cpp::radical_method_direct_bool0(dp_curr) == nullptr,
              "obj0 method does not match direct_void0 or direct_bool0");
        CHECK(il2cpp::radical_method_direct_bool0(awake_m) == nullptr &&
                  il2cpp::radical_method_direct_obj0(awake_m) == nullptr,
              "void0 method does not match direct_bool0 or direct_obj0");

        const MethodInfo* make_dp = il2cpp::il2cpp_class_get_method_from_name(game_cls, "MakeDirectEnumerator", 3);
        CHECK(make_dp != nullptr, "found MakeDirectEnumerator");

        // 15a. Stepping DirectCoroutineProbe via direct_bool0 / direct_obj0 (alternating string and null yields)
        //      plus parity via il2cpp_runtime_invoke.
        {
            int32_t lim = 3, thr_step = 0;
            uint8_t thr_cur = 0;
            void* margs[3] = {&lim, &thr_step, &thr_cur};
            exc = nullptr;
            Il2CppObject* en = il2cpp::il2cpp_runtime_invoke(make_dp, nullptr, margs, &exc);
            CHECK(exc == nullptr && en != nullptr, "MakeDirectEnumerator(3, 0, false)");

            bool moved = false;
            Il2CppObject* cur = nullptr;
            exc = il2cpp::radical_invoke_direct_bool0(dp_move_fn, en, &moved);
            CHECK(exc == nullptr && moved, "direct step 1 MoveNext == true");
            exc = il2cpp::radical_invoke_direct_obj0(dp_curr_fn, en, &cur);
            CHECK(exc == nullptr && cur != nullptr && str_ascii(cur) == "step-tag", "direct step 1 Current == step-tag");

            // Step 2 via il2cpp_runtime_invoke to verify direct_kind=2/3 also work through il2cpp_runtime_invoke.
            Il2CppObject* boxed_b = il2cpp::il2cpp_runtime_invoke(dp_move, en, nullptr, &exc);
            CHECK(exc == nullptr && boxed_b != nullptr &&
                      *static_cast<uint8_t*>(il2cpp::il2cpp_object_unbox(boxed_b)) == 1,
                  "il2cpp_runtime_invoke on direct_bool0 returns boxed true");
            cur = il2cpp::il2cpp_runtime_invoke(dp_curr, en, nullptr, &exc);
            CHECK(exc == nullptr && cur == nullptr, "il2cpp_runtime_invoke on direct_obj0 returns null on even step");

            exc = il2cpp::radical_invoke_direct_bool0(dp_move_fn, en, &moved);
            CHECK(exc == nullptr && moved, "direct step 3 MoveNext == true");
            exc = il2cpp::radical_invoke_direct_obj0(dp_curr_fn, en, &cur);
            CHECK(exc == nullptr && str_ascii(cur) == "step-tag", "direct step 3 Current == step-tag");

            exc = il2cpp::radical_invoke_direct_bool0(dp_move_fn, en, &moved);
            CHECK(exc == nullptr && !moved, "direct step 4 MoveNext == false");
        }

        // 15b. Exception propagation out of direct_bool0 (MoveNext) and direct_obj0 (get_Current).
        {
            int32_t lim = 5, thr_step = 2;
            uint8_t thr_cur = 0;
            void* margs[3] = {&lim, &thr_step, &thr_cur};
            exc = nullptr;
            Il2CppObject* en = il2cpp::il2cpp_runtime_invoke(make_dp, nullptr, margs, &exc);
            CHECK(exc == nullptr && en != nullptr, "MakeDirectEnumerator throwing MoveNext");
            bool moved = false;
            exc = il2cpp::radical_invoke_direct_bool0(dp_move_fn, en, &moved);
            CHECK(exc == nullptr && moved, "step 1 before throw succeeds");
            moved = true;
            exc = il2cpp::radical_invoke_direct_bool0(dp_move_fn, en, &moved);
            char ebuf[256] = {0};
            if (exc) il2cpp::il2cpp_format_exception(exc, ebuf, sizeof ebuf);
            CHECK(exc != nullptr && !moved && std::strstr(ebuf, "movenext-boom") != nullptr,
                  "radical_invoke_direct_bool0 catches exception and zeroes out_result");

            lim = 5;
            thr_step = 0;
            thr_cur = 1;
            Il2CppObject* en2 = il2cpp::il2cpp_runtime_invoke(make_dp, nullptr, margs, &exc);
            CHECK(exc == nullptr && en2 != nullptr, "MakeDirectEnumerator throwing Current");
            exc = il2cpp::radical_invoke_direct_bool0(dp_move_fn, en2, &moved);
            CHECK(exc == nullptr && moved, "MoveNext succeeds before throwing Current");
            Il2CppObject* cur = en2;
            exc = il2cpp::radical_invoke_direct_obj0(dp_curr_fn, en2, &cur);
            std::memset(ebuf, 0, sizeof ebuf);
            if (exc) il2cpp::il2cpp_format_exception(exc, ebuf, sizeof ebuf);
            CHECK(exc != nullptr && cur == nullptr && std::strstr(ebuf, "current-boom") != nullptr,
                  "radical_invoke_direct_obj0 catches exception and nulls out_result");
        }

        // 15c. Zero System.Boolean boxing proof: 4000 direct MoveNext + get_Current calls allocate 0 heap bytes.
        {
            int32_t lim = 4001, thr_step = 0;
            uint8_t thr_cur = 0;
            void* margs[3] = {&lim, &thr_step, &thr_cur};
            exc = nullptr;
            Il2CppObject* en = il2cpp::il2cpp_runtime_invoke(make_dp, nullptr, margs, &exc);
            CHECK(exc == nullptr && en != nullptr, "MakeDirectEnumerator(4001)");
            bool moved = false;
            Il2CppObject* cur = nullptr;
            // Warm up 1 step and settle the heap.
            CHECK(il2cpp::radical_invoke_direct_bool0(dp_move_fn, en, &moved) == nullptr && moved, "warmup MoveNext");
            CHECK(il2cpp::radical_invoke_direct_obj0(dp_curr_fn, en, &cur) == nullptr, "warmup Current");
            il2cpp::il2cpp_gc_collect(0);
            const int64_t used_before = il2cpp::il2cpp_gc_get_used_size();
            for (int i = 0; i < 4000; ++i) {
                exc = il2cpp::radical_invoke_direct_bool0(dp_move_fn, en, &moved);
                CHECK(exc == nullptr && moved, "zero-alloc direct MoveNext");
                exc = il2cpp::radical_invoke_direct_obj0(dp_curr_fn, en, &cur);
                CHECK(exc == nullptr, "zero-alloc direct Current");
            }
            const int64_t used_after = il2cpp::il2cpp_gc_get_used_size();
            CHECK(used_after == used_before,
                  "4000 direct MoveNext + get_Current calls allocate 0 GC bytes (no System.Boolean boxing)");
            std::printf("Direct bool0/obj0 zero-boxing check OK (4000 steps, heap delta=%lld bytes)\n",
                        static_cast<long long>(used_after - used_before));
        }

        // 15d. Compiler-generated C# yield iterator uses direct_bool0 + direct_obj0.
        {
            const MethodInfo* make_y = il2cpp::il2cpp_class_get_method_from_name(game_cls, "MakeYieldCoroutine", 0);
            CHECK(make_y != nullptr, "found MakeYieldCoroutine");
            exc = nullptr;
            Il2CppObject* y_en = il2cpp::il2cpp_runtime_invoke(make_y, nullptr, nullptr, &exc);
            CHECK(exc == nullptr && y_en != nullptr, "MakeYieldCoroutine returned iterator");
            Il2CppClass* yk = il2cpp::il2cpp_object_get_class(y_en);
            const MethodInfo* ym = il2cpp::il2cpp_class_get_method_from_name(yk, "MoveNext", 0);
            if (!ym) ym = il2cpp::il2cpp_class_get_method_from_name(yk, "System.Collections.IEnumerator.MoveNext", 0);
            const MethodInfo* yc = il2cpp::il2cpp_class_get_method_from_name(yk, "System.Collections.IEnumerator.get_Current", 0);
            if (!yc) yc = il2cpp::il2cpp_class_get_method_from_name(yk, "get_Current", 0);
            CHECK(ym != nullptr && yc != nullptr, "found compiler iterator MoveNext and get_Current");
            void* ym_fn = il2cpp::radical_method_direct_bool0(ym);
            void* yc_fn = il2cpp::radical_method_direct_obj0(yc);
            CHECK(ym_fn != nullptr && yc_fn != nullptr, "compiler iterator uses direct_bool0 and direct_obj0");
            bool moved = false;
            Il2CppObject* cur = nullptr;
            CHECK(il2cpp::radical_invoke_direct_bool0(ym_fn, y_en, &moved) == nullptr && moved, "yield step 1");
            CHECK(il2cpp::radical_invoke_direct_obj0(yc_fn, y_en, &cur) == nullptr && cur == nullptr, "yield step 1 == null");
            CHECK(il2cpp::radical_invoke_direct_bool0(ym_fn, y_en, &moved) == nullptr && moved, "yield step 2");
            CHECK(il2cpp::radical_invoke_direct_obj0(yc_fn, y_en, &cur) == nullptr && str_ascii(cur) == "yield-second",
                  "yield step 2 == yield-second");
            CHECK(il2cpp::radical_invoke_direct_bool0(ym_fn, y_en, &moved) == nullptr && !moved, "yield step 3 done");
        }

        // 15e. Boxed value-type (struct) enumerator: direct hooks return null and il2cpp_runtime_invoke mutates in place.
        {
            const MethodInfo* make_s = il2cpp::il2cpp_class_get_method_from_name(game_cls, "MakeBoxedStructEnumerator", 0);
            CHECK(make_s != nullptr, "found MakeBoxedStructEnumerator");
            exc = nullptr;
            Il2CppObject* s_en = il2cpp::il2cpp_runtime_invoke(make_s, nullptr, nullptr, &exc);
            CHECK(exc == nullptr && s_en != nullptr, "MakeBoxedStructEnumerator returned boxed struct");
            Il2CppClass* sk = il2cpp::il2cpp_object_get_class(s_en);
            CHECK(sk != nullptr && il2cpp::il2cpp_class_is_valuetype(sk), "StructEnumeratorProbe is a value type");
            const MethodInfo* sm = il2cpp::il2cpp_class_get_method_from_name(sk, "MoveNext", 0);
            const MethodInfo* sc = il2cpp::il2cpp_class_get_method_from_name(sk, "get_Current", 0);
            CHECK(sm != nullptr && sc != nullptr, "found StructEnumeratorProbe.MoveNext and get_Current");
            CHECK(il2cpp::radical_method_direct_bool0(sm) == nullptr &&
                      il2cpp::radical_method_direct_obj0(sc) == nullptr,
                  "value-type enumerator declines direct_bool0 / direct_obj0");
            Il2CppObject* b1 = il2cpp::il2cpp_runtime_invoke(sm, s_en, nullptr, &exc);
            CHECK(exc == nullptr && b1 != nullptr && *static_cast<uint8_t*>(il2cpp::il2cpp_object_unbox(b1)) == 1,
                  "boxed struct step 1 == true");
            Il2CppObject* c1 = il2cpp::il2cpp_runtime_invoke(sc, s_en, nullptr, &exc);
            CHECK(exc == nullptr && str_ascii(c1) == "s1", "boxed struct step 1 Current == s1");
            Il2CppObject* b2 = il2cpp::il2cpp_runtime_invoke(sm, s_en, nullptr, &exc);
            CHECK(exc == nullptr && b2 != nullptr && *static_cast<uint8_t*>(il2cpp::il2cpp_object_unbox(b2)) == 1,
                  "boxed struct step 2 == true (in-place mutation preserved)");
            Il2CppObject* c2 = il2cpp::il2cpp_runtime_invoke(sc, s_en, nullptr, &exc);
            CHECK(exc == nullptr && str_ascii(c2) == "s2", "boxed struct step 2 Current == s2");
            Il2CppObject* b3 = il2cpp::il2cpp_runtime_invoke(sm, s_en, nullptr, &exc);
            CHECK(exc == nullptr && b3 != nullptr && *static_cast<uint8_t*>(il2cpp::il2cpp_object_unbox(b3)) == 0,
                  "boxed struct step 3 == false");
        }

        // 15f. Lazy .cctor promotion on CctorEnumeratorProbe: null before .cctor, promoted after first invoke.
        {
            Il2CppClass* ck = find_class_any("RadicalBridgeTest", "CctorEnumeratorProbe");
            CHECK(ck != nullptr, "found CctorEnumeratorProbe");
            const MethodInfo* cm = il2cpp::il2cpp_class_get_method_from_name(ck, "MoveNext", 0);
            const MethodInfo* cc = il2cpp::il2cpp_class_get_method_from_name(ck, "get_Current", 0);
            FieldInfo* init_f = il2cpp::il2cpp_class_get_field_from_name(ck, "InitCount");
            CHECK(cm != nullptr && cc != nullptr && init_f != nullptr, "found CctorEnumeratorProbe members");
            CHECK(il2cpp::radical_method_direct_bool0(cm) == nullptr &&
                      il2cpp::radical_method_direct_obj0(cc) == nullptr,
                  "direct_bool0/obj0 stay null while CctorEnumeratorProbe .cctor has not run");
            Il2CppObject* c_en = il2cpp::il2cpp_object_new(ck);
            CHECK(c_en != nullptr, "allocated CctorEnumeratorProbe");
            exc = nullptr;
            Il2CppObject* b1 = il2cpp::il2cpp_runtime_invoke(cm, c_en, nullptr, &exc);
            CHECK(exc == nullptr && b1 != nullptr && *static_cast<uint8_t*>(il2cpp::il2cpp_object_unbox(b1)) == 1,
                  "first MoveNext via il2cpp_runtime_invoke runs .cctor");
            int32_t init_cnt = 0;
            il2cpp::il2cpp_field_static_get_value(init_f, &init_cnt);
            CHECK(init_cnt == 1, "CctorEnumeratorProbe .cctor ran exactly once");
            void* cm_fn = il2cpp::radical_method_direct_bool0(cm);
            void* cc_fn = il2cpp::radical_method_direct_obj0(cc);
            CHECK(cm_fn != nullptr && cc_fn != nullptr, "CctorEnumeratorProbe promoted to direct_bool0/obj0 after .cctor");
            Il2CppObject* cur = nullptr;
            CHECK(il2cpp::radical_invoke_direct_obj0(cc_fn, c_en, &cur) == nullptr && str_ascii(cur) == "cctor-first",
                  "promoted direct Current == cctor-first");
            bool moved = false;
            CHECK(il2cpp::radical_invoke_direct_bool0(cm_fn, c_en, &moved) == nullptr && moved, "promoted step 2");
            CHECK(il2cpp::radical_invoke_direct_bool0(cm_fn, c_en, &moved) == nullptr && moved, "promoted step 3");
            CHECK(il2cpp::radical_invoke_direct_bool0(cm_fn, c_en, &moved) == nullptr && !moved, "promoted step 4 done");
            il2cpp::il2cpp_field_static_get_value(init_f, &init_cnt);
            CHECK(init_cnt == 1, "CctorEnumeratorProbe .cctor still ran only once");
        }
        std::printf("Direct bool0/obj0 + struct fallback + cctor promotion checks OK\n");
    }

    // 16. ECMA-335 pseudo-custom attributes (NonSerialized, Serializable, In, Out, Optional)
    //     on fields, types (including non-inherited Derived & enums), parameters, and open generics.
    {
        const MethodInfo* pseudo_m = il2cpp::il2cpp_class_get_method_from_name(game_cls, "PseudoCustomAttributesProbe", 0);
        CHECK(pseudo_m != nullptr, "found GameBehaviour.PseudoCustomAttributesProbe");
        exc = nullptr;
        Il2CppObject* pseudo_box = il2cpp::il2cpp_runtime_invoke(pseudo_m, nullptr, nullptr, &exc);
        if (exc) {
            char pbuf[512] = {0};
            il2cpp::il2cpp_format_exception(exc, pbuf, sizeof(pbuf));
            std::fprintf(stderr, "PseudoCustomAttributesProbe threw: %s\n", pbuf);
        }
        CHECK(exc == nullptr && pseudo_box != nullptr, "PseudoCustomAttributesProbe threw no exception");
        int32_t pseudo_rc = *static_cast<int32_t*>(il2cpp::il2cpp_object_unbox(pseudo_box));
        if (pseudo_rc != 0) {
            std::fprintf(stderr, "PseudoCustomAttributesProbe returned error code %d\n", pseudo_rc);
        }
        CHECK(pseudo_rc == 0, "PseudoCustomAttributesProbe returned 0");
        std::printf("ECMA-335 pseudo-custom attributes checks OK\n");
    }

    // 17. dn2cpp bridge C-heap memory stats export.
    {
        CHECK(il2cpp::radical_dn2cpp_bridge_memory_stats != nullptr,
              "radical_dn2cpp_bridge_memory_stats exported by dn2cpp bridge");
        RadicalDn2CppBridgeMemoryStats ms{};
        il2cpp::radical_dn2cpp_bridge_memory_stats(&ms);
        CHECK(ms.static_class_count > 0 && ms.static_classes_bytes > 0,
              "bridge memory stats reports non-zero static classes");
        CHECK(ms.static_tables_bytes > 0 && ms.lazy_members_bytes > 0 && ms.icalls_bytes > 0,
              "bridge memory stats reports non-zero static tables, lazy members, and icalls");
        CHECK(ms.loaded_field_classes > 0 && ms.loaded_method_classes > 0,
              "bridge memory stats tracks loaded field and method classes");
        CHECK(ms.total_bytes == ms.static_classes_bytes + ms.static_tables_bytes + ms.lazy_members_bytes +
                                    ms.dynamic_meta_bytes + ms.icalls_bytes,
              "bridge memory stats total_bytes equals sum of subcategories");
        CHECK(ms.total_blocks > 0, "bridge memory stats total_blocks > 0");
        std::printf("Bridge C-heap memory stats OK (total=%.2f KiB, %llu blks, %u+%u classes)\n",
                    double(ms.total_bytes) / 1024.0, (unsigned long long)ms.total_blocks,
                    ms.static_class_count, ms.dynamic_class_count);
    }

    std::printf("DN2CPP_RADICAL_HOST_TEST_OK ret=%d report=%s exc=%s\n", ret, g_last_report.c_str(), exc_buf);
    return 0;
}

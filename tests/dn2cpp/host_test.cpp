// End-to-end host test: loads a dn2cpp-compiled GameAssembly.dll through Radical's
// real runtime/scripting/il2cpp_api.cpp loader and verifies icalls, fields,
// [SerializeField], il2cpp_runtime_invoke, exceptions, arrays, strings, and GCHandles.
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <string>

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

    // 6. Exception propagation through il2cpp_runtime_invoke.
    il2cpp::il2cpp_runtime_invoke(boom_m, inst, nullptr, &exc);
    CHECK(exc != nullptr, "ThrowBoom produced Il2CppException*");
    char exc_buf[256] = {0};
    il2cpp::il2cpp_format_exception(exc, exc_buf, sizeof(exc_buf));
    CHECK(std::strstr(exc_buf, "boom-from-managed") != nullptr, "il2cpp_format_exception contains message");

    // 7. Strings, arrays (il2cpp_array_data_ptr), and GCHandles.
    Il2CppString* s = il2cpp::il2cpp_string_new("RadicalAOT");
    CHECK(il2cpp::il2cpp_string_length(s) == 10, "il2cpp_string_length == 10");

    Il2CppGCHandle h = il2cpp::il2cpp_gchandle_new(inst, false);
    CHECK(h != nullptr, "il2cpp_gchandle_new non-null");
    CHECK(il2cpp::il2cpp_gchandle_get_target(h) == inst, "il2cpp_gchandle_get_target matches");
    il2cpp::il2cpp_gchandle_free(h);

    Il2CppArray* arr = il2cpp::il2cpp_array_new(game_cls, 4);
    CHECK(arr != nullptr && il2cpp::il2cpp_array_length(arr) == 4, "il2cpp_array_new length == 4");
    auto** elems = static_cast<Il2CppObject**>(il2cpp::il2cpp_array_data_ptr(arr));
    CHECK(elems != nullptr, "il2cpp_array_data_ptr non-null");
    il2cpp::il2cpp_gc_wbarrier_set_field(reinterpret_cast<Il2CppObject*>(arr),
                                         reinterpret_cast<void**>(&elems[2]), inst);
    CHECK(elems[2] == inst, "array element write barrier round-trip");

    std::printf("DN2CPP_RADICAL_HOST_TEST_OK ret=%d report=%s exc=%s\n", ret, g_last_report.c_str(), exc_buf);
    return 0;
}

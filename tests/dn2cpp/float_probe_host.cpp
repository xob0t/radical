// Loads a dn2cpp GameAssembly.dll through Radical's il2cpp_api loader, calls the static string Run() of the class
// named on the command line and prints what it returns (tests/dn2cpp/float_semantics_test.py).
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <string>

#include "scripting/il2cpp_api.h"

namespace {

void* resolve_export(const char* name, void* ctx) {
    return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(ctx), name));
}

Il2CppClass* find_class(const char* ns, const char* name) {
    size_t count = 0;
    const Il2CppAssembly** asms = il2cpp::il2cpp_domain_get_assemblies(il2cpp::il2cpp_domain_get(), &count);
    for (size_t i = 0; i < count; ++i) {
        const Il2CppImage* img = il2cpp::il2cpp_assembly_get_image(asms[i]);
        if (Il2CppClass* k = il2cpp::il2cpp_class_from_name(img, ns, name)) return k;
    }
    return nullptr;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 4) {
        std::fprintf(stderr, "usage: float_probe_host <GameAssembly.dll> <namespace> <class>\n");
        return 2;
    }
    HMODULE dll = LoadLibraryA(argv[1]);
    if (!dll || !il2cpp::load(resolve_export, dll)) {
        std::fprintf(stderr, "FAIL: cannot load %s\n", argv[1]);
        return 1;
    }
    if (il2cpp::il2cpp_init("FloatProbe") != 1) {
        std::fprintf(stderr, "FAIL: il2cpp_init\n");
        return 1;
    }
    Il2CppClass* cls = find_class(argv[2], argv[3]);
    const MethodInfo* run = cls ? il2cpp::il2cpp_class_get_method_from_name(cls, "Run", 0) : nullptr;
    if (!run) {
        std::fprintf(stderr, "FAIL: no %s.%s::Run()\n", argv[2], argv[3]);
        return 1;
    }
    Il2CppException* exc = nullptr;
    auto* s = reinterpret_cast<Il2CppString*>(il2cpp::il2cpp_runtime_invoke(run, nullptr, nullptr, &exc));
    if (exc || !s) {
        std::fprintf(stderr, "FAIL: Run() threw or returned null\n");
        return 1;
    }
    std::string out;
    const Il2CppChar* chars = il2cpp::il2cpp_string_chars(s);
    for (int32_t i = 0, n = il2cpp::il2cpp_string_length(s); i < n; ++i) out.push_back(static_cast<char>(chars[i] & 0x7F));
    std::fputs(out.c_str(), stdout);
    return 0;
}

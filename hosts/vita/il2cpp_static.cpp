// The IL2CPP API bound statically: on the Vita, libil2cpp is linked into the eboot (il2cpp-vita), so every function
// scripting/il2cpp_api.h lists is resolved at link time instead of from GameAssembly.dll by name, as on PC.
//
// The functions are declared here with the API header's opaque types, with C linkage, so they bind to libil2cpp's
// own definitions by name. This file includes no Unity header: Radical holds no copy of them.
#include <cstring>

#include "scripting/il2cpp_api.h"

extern "C" {
#define RADICAL_DECLARE_EXTERN(ret, name, params, required) ret name params;
RADICAL_IL2CPP_FUNCTIONS(RADICAL_DECLARE_EXTERN)
#undef RADICAL_DECLARE_EXTERN
}

void* radical_il2cpp_static_resolve(const char* name, void*) {
    struct Entry {
        const char* name;
        void* fn;
    };
    static const Entry table[] = {
#define RADICAL_ENTRY(ret, name, params, required) {#name, reinterpret_cast<void*>(&::name)},
        RADICAL_IL2CPP_FUNCTIONS(RADICAL_ENTRY)
#undef RADICAL_ENTRY
    };
    for (const Entry& e : table)
        if (std::strcmp(e.name, name) == 0) return e.fn;
    return nullptr;
}

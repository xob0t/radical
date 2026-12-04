// The IL2CPP API bound statically: on the Vita, dn2cpp (runtime/dn2cpp) implements it and is linked into the
// eboot, so every function scripting/il2cpp_api.h lists is resolved at link time instead
// of from GameAssembly.dll by name, as on PC.
//
// Optional exports (required == false) are declared weak, so a function the runtime doesn't implement resolves to
// null and the host checks for it, as it does for a GameAssembly.dll on PC. This file includes no Unity header:
// Radical holds no copy of them.
#include <cstring>

#include "scripting/il2cpp_api.h"

#define RADICAL_WEAK_false __attribute__((weak))
#define RADICAL_WEAK_true
#define RADICAL_WEAK_ATTR(req) RADICAL_WEAK_##req

extern "C" {
#define RADICAL_DECLARE_EXTERN(ret, name, params, required) RADICAL_WEAK_ATTR(required) ret name params;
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

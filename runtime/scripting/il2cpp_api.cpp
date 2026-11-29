#include "scripting/il2cpp_api.h"

#include "core/log.h"

namespace il2cpp {

#define RADICAL_DEFINE_FN(ret, name, params, required) name##_fn name = nullptr;
RADICAL_IL2CPP_FUNCTIONS(RADICAL_DEFINE_FN)
#undef RADICAL_DEFINE_FN

bool load(void* (*resolve)(const char* name, void* ctx), void* ctx) {
    bool ok = true;
#define RADICAL_LOAD_FN(ret, name, params, required)                         \
    name = reinterpret_cast<name##_fn>(resolve(#name, ctx));                \
    if (!name) {                                                            \
        if (required) {                                                     \
            RERROR("il2cpp", "missing required export %s", #name);          \
            ok = false;                                                     \
        } else {                                                            \
            RWARN("il2cpp", "missing optional export %s", #name);           \
        }                                                                   \
    }
    RADICAL_IL2CPP_FUNCTIONS(RADICAL_LOAD_FN)
#undef RADICAL_LOAD_FN
    return ok;
}

}  // namespace il2cpp

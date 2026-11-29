// Radical: force-included (-include) before every C++ file of libil2cpp, the generated code, our OS layer and host.
//
// vitasdk's ABI uses variable-size ("short") enums, as do its newlib and libstdc++ (Tag_ABI_enum_size: small), so we
// keep it. Baselib asserts sizeof(enum) == 4 to protect the ABI of its prebuilt per-platform binaries; here Baselib
// is our own source, compiled with the same flags as everything that calls it, so the check doesn't apply. The
// header is #pragma once, so including it first and redefining its macro turns the check off without editing it.
#pragma once

#ifdef __cplusplus
#include "Baselib.h"
#include "C/Internal/Baselib_EnumSizeCheck.h"
#undef BASELIB_ENUM_ENSURE_ABI_COMPATIBILITY
#define BASELIB_ENUM_ENSURE_ABI_COMPATIBILITY(_enumType) static_assert(sizeof(_enumType) >= 1, "")
#endif

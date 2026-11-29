// Radical: Baselib error state on the PS Vita: native errors are newlib errno values or SCE kernel error codes.
#pragma once

typedef enum Baselib_ErrorState_NativeErrorCodeType_PlatformDefined_t
{
    Baselib_ErrorState_NativeErrorCodeType_errno = Baselib_ErrorState_NativeErrorCodeType_PlatformDefined,
    Baselib_ErrorState_NativeErrorCodeType_SceError,
} Baselib_ErrorState_NativeErrorCodeType_PlatformDefined_t;

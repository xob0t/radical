// Radical: Baselib dynamic libraries on the PS Vita. There is no dlopen; Baselib_DynamicLibrary_* report failure
// (il2cpp-vita/baselib/src/Baselib_Vita.cpp) and P/Invoke goes through "__Internal", which links directly.
#pragma once

typedef enum Baselib_DynamicLibrary_NativeHandleType
{
    Baselib_DynamicLibrary_VitaNone = 1,
} Baselib_DynamicLibrary_NativeHandleType;

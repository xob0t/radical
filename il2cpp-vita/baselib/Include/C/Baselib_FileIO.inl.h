// Radical: Baselib file I/O on the PS Vita, over newlib file descriptors (which vitasdk maps to sceIo).
#pragma once

typedef enum Baselib_FileIO_NativeHandleType
{
    Baselib_FileIO_NativeHandleType_PosixFd = 1,
} Baselib_FileIO_NativeHandleType;

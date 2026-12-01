# Unity 6000.0.60f1's libil2cpp and Boehm GC built with vitasdk GCC against our platform layer: the libraries every
# Vita program with IL2CPP output links. Included by il2cpp-vita/CMakeLists.txt (gate 1's test program) and by
# hosts/vita/game.cmake (a game's code under Radical's engine).
#
# Needs UNITY_IL2CPP (Unity's Editor/Data/il2cpp: libil2cpp and external/), read in place; nothing of it is copied
# into this repo. Defines:
#   vita_gc, il2cpp_vm, il2cpp_vita_os                static libraries
#   RADICAL_IL2CPP_DEFINES, _INCLUDES, _FLAGS, _PREFIX what code that includes libil2cpp's headers is built with
#   RADICAL_IL2CPP_LINK_OPTIONS, _SYSTEM_LIBS          what a program that links them needs
#   RADICAL_IL2CPP_WRITE_BARRIERS                      1 if IL2CPP's write barriers are built in, else 0
#   radical_il2cpp_generated(<target> <dir>)           a static library of il2cpp.exe's C++ output in <dir>
# Options: RADICAL_GC_INCREMENTAL, RADICAL_GC_TIME_SLICE_MS, RADICAL_OPT, RADICAL_MIN_THREAD_STACK_KB.

set(UNITY_IL2CPP "" CACHE PATH "Unity's Editor/Data/il2cpp (libil2cpp and external/)")
option(RADICAL_GC_INCREMENTAL "Boehm incremental mode with IL2CPP write barriers" OFF)
# Incremental mode's time slice: the longest a stop of the world may mark before it gives up and leaves the rest to
# increments (bdwgc's GC_time_limit), and what the player's frame-end slice may spend (runtime/scripting/gc.h). Unity's
# default, and what the PC target builds with (il2cpp.exe --incremental-g-c-time-slice=3).
set(RADICAL_GC_TIME_SLICE_MS "3" CACHE STRING "incremental GC time slice in ms (RADICAL_GC_INCREMENTAL only)")
set(RADICAL_OPT "-O2" CACHE STRING "optimization flags for Unity's code and the generated code")
# The sceKernelCreateThread wrap (gc/vita_platform.inc) gives every thread at least this much stack. Gate 1 needs
# 64 KiB (GC_clear_stack scrubs 8 KiB below sp). The engine's own threads (audio output, the mixer's streamer) need
# 256 KiB, and hosts/vita/game.cmake sets that.
set(RADICAL_MIN_THREAD_STACK_KB "64" CACHE STRING "smallest thread stack the thread-creation wrap allows, in KiB")
if(NOT UNITY_IL2CPP)
  message(FATAL_ERROR "UNITY_IL2CPP is not set")
endif()

set(_L ${UNITY_IL2CPP}/libil2cpp)
set(_E ${UNITY_IL2CPP}/external)
set(_V ${CMAKE_CURRENT_LIST_DIR})

# ---- Flags shared by everything that includes libil2cpp's headers ----
set(RADICAL_IL2CPP_DEFINES
  IL2CPP_USE_PLATFORM_CONFIG=1
  RUNTIME_IL2CPP=1
  BASELIB_INLINE_NAMESPACE=il2cpp_baselib
  IL2CPP_MONO_DEBUGGER_DISABLED
  # Boehm, as Unity builds it (Unity.IL2CPP.Bee.BuildLogic), without mmap (the Vita has none: PLATFORM_GETMEM).
  ALL_INTERIOR_POINTERS=1 GC_GCJ_SUPPORT=1 JAVA_FINALIZATION=1 NO_EXECUTE_PERMISSION=1 GC_NO_THREADS_DISCOVERY=1
  IGNORE_DYNAMIC_LOADING=1 GC_DONT_REGISTER_MAIN_STATIC_DATA=1 GC_THREADS=1 GC_NOT_DLL HAVE_BDWGC_GC HAVE_BOEHM_GC
  DEFAULT_GC_NAME="BDWGC" GC_VERSION_MAJOR=7 GC_VERSION_MINOR=7 GC_VERSION_MICRO=0
  NDEBUG
)
if(RADICAL_GC_INCREMENTAL)
  if(NOT RADICAL_GC_TIME_SLICE_MS MATCHES "^[1-9][0-9]*$")
    message(FATAL_ERROR "RADICAL_GC_TIME_SLICE_MS=${RADICAL_GC_TIME_SLICE_MS}: a whole number of ms, 1 or more")
  endif()
  list(APPEND RADICAL_IL2CPP_DEFINES IL2CPP_ENABLE_WRITE_BARRIERS=1
    IL2CPP_INCREMENTAL_TIME_SLICE=${RADICAL_GC_TIME_SLICE_MS})
  set(RADICAL_IL2CPP_WRITE_BARRIERS 1)
else()
  set(RADICAL_IL2CPP_WRITE_BARRIERS 0)
endif()
# RADICAL_IL2CPP_WRITE_BARRIERS (1 or 0): whether this build has IL2CPP's write barriers, for a host that must know
# (hosts/vita/game_main.cpp refuses the environment that would turn Boehm's incremental mode on without them).

set(RADICAL_IL2CPP_INCLUDES
  ${_V}/config
  ${_V}/baselib/Include
  ${_E}/baselib/Include
  ${_L}
  ${_L}/pch
  ${_E}/bdwgc/include
  ${_E}/xxHash
  ${_E}/zlib
  ${_L}/os/ClassLibraryPAL/brotli/include
)

# Unity's code is compiled as is, so its warnings are not ours to fix.
set(_UNITY_WARN -w)
# C# integer arithmetic wraps and IL2CPP emits it as plain signed C++ arithmetic, so signed overflow must be
# defined (-fwrapv; Unity's GNU toolchain passes -fno-strict-overflow). .NET floating point does no fused multiply-add.
# -U_GNU_SOURCE: Radical's own build defines it for newlib (the root CMakeLists.txt), but with it newlib declares the
# GNU strerror_r, and libil2cpp's class-library PAL expects the POSIX one. Unity's code is built as gate 1 built it.
separate_arguments(_RADICAL_OPT_LIST UNIX_COMMAND "${RADICAL_OPT}")
set(RADICAL_IL2CPP_FLAGS ${_RADICAL_OPT_LIST} -g -ffunction-sections -fdata-sections -fno-strict-aliasing -fno-strict-overflow
  -fwrapv -ffp-contract=off -fexceptions -U_GNU_SOURCE)
# C++ only: config/radical-prefix.h (Baselib's enum-size guard, see there).
set(RADICAL_IL2CPP_PREFIX $<$<COMPILE_LANGUAGE:CXX>:-include ${_V}/config/radical-prefix.h>)

# ---- Boehm GC: Unity's single-file build plus our PS Vita platform hooks, as one translation unit ----
add_library(vita_gc STATIC ${_V}/gc/vita_gc.c)
target_include_directories(vita_gc PRIVATE ${_V}/gc ${_V}/gc/shim ${_E}/bdwgc/include ${_E}/bdwgc)
math(EXPR _MIN_STACK "${RADICAL_MIN_THREAD_STACK_KB} * 1024")
# C11 atomics through GCC's builtins instead of libatomic_ops (ldrex/strex on ARMv7).
target_compile_definitions(vita_gc PRIVATE ${RADICAL_IL2CPP_DEFINES} GC_BUILTIN_ATOMIC
  RADICAL_MIN_THREAD_STACK=${_MIN_STACK})
target_compile_options(vita_gc PRIVATE ${RADICAL_IL2CPP_FLAGS} ${_UNITY_WARN})

# ---- libil2cpp ----
file(GLOB_RECURSE _LIBIL2CPP_SOURCES ${_L}/*.cpp)
list(FILTER _LIBIL2CPP_SOURCES EXCLUDE REGEX "/(os/Win32|os/WinRT|os/WindowsGames|os/OSX|os/Android|os/Emscripten|os/Linux|pch)/")
list(FILTER _LIBIL2CPP_SOURCES EXCLUDE REGEX "/il2cpp-benchmark-support\\.cpp$")
file(GLOB_RECURSE _BROTLI_SOURCES ${_L}/os/ClassLibraryPAL/brotli/*.c)
file(GLOB _ZLIB_SOURCES ${_E}/zlib/*.c)
file(GLOB_RECURSE _VITA_OS_SOURCES ${_V}/os/*.cpp ${_V}/baselib/src/*.cpp ${_V}/baselib/src/*.c)

add_library(il2cpp_vm STATIC ${_LIBIL2CPP_SOURCES} ${_BROTLI_SOURCES} ${_ZLIB_SOURCES} ${_E}/xxHash/xxhash.c)
target_include_directories(il2cpp_vm PUBLIC ${RADICAL_IL2CPP_INCLUDES})
target_compile_definitions(il2cpp_vm PUBLIC ${RADICAL_IL2CPP_DEFINES})
target_compile_options(il2cpp_vm PRIVATE ${RADICAL_IL2CPP_PREFIX} ${RADICAL_IL2CPP_FLAGS} ${_UNITY_WARN})
set_target_properties(il2cpp_vm PROPERTIES CXX_STANDARD 17 CXX_EXTENSIONS ON)

add_library(il2cpp_vita_os STATIC ${_VITA_OS_SOURCES})
target_include_directories(il2cpp_vita_os PRIVATE ${_V}/os ${RADICAL_IL2CPP_INCLUDES})
target_compile_definitions(il2cpp_vita_os PRIVATE ${RADICAL_IL2CPP_DEFINES})
target_compile_options(il2cpp_vita_os PRIVATE ${RADICAL_IL2CPP_PREFIX} ${RADICAL_IL2CPP_FLAGS} -Wall -Wno-unused-function)
set_target_properties(il2cpp_vita_os PROPERTIES CXX_STANDARD 17 CXX_EXTENSIONS ON)

# ---- IL2CPP's output: one static library per program ----
function(radical_il2cpp_generated target dir)
  file(GLOB _sources ${dir}/*.cpp ${dir}/*.c)
  if(NOT _sources)
    message(FATAL_ERROR "no IL2CPP output (*.cpp, *.c) in ${dir}")
  endif()
  add_library(${target} STATIC ${_sources})
  target_include_directories(${target} PRIVATE ${RADICAL_IL2CPP_INCLUDES} ${dir})
  target_compile_definitions(${target} PRIVATE ${RADICAL_IL2CPP_DEFINES})
  target_compile_options(${target} PRIVATE ${RADICAL_IL2CPP_PREFIX} ${RADICAL_IL2CPP_FLAGS} ${_UNITY_WARN})
  set_target_properties(${target} PROPERTIES CXX_STANDARD 17 CXX_EXTENSIONS ON)
endfunction()

# What a program that links these needs:
# --wrap=sceKernelCreateThread: every thread (pthread-embedded's too) is created with SCE_KERNEL_THREAD_ATTR_VM, so
# the collector can suspend it and read its registers, and with at least RADICAL_MIN_THREAD_STACK_KB of stack
# (gc/vita_platform.inc). It must be the program's only wrap of that call. Radical's engine threads that never run
# managed code call __real_sceKernelCreateThread and get ordinary attributes (runtime/core/native_thread.h).
# --wrap=GC_register_my_thread: the collector records each thread's stack bounds.
# --wrap=sysconf: the processor count newlib's sysconf doesn't know (os/Vita/Stubs.cpp).
# --wrap=arc4random_buf: SystemNative_GetNonCryptographicallySecureRandomBytes (System.Random's seed) uses
# deterministic xorshift64 under RADICAL_FIXED_DT, matching PC's BCryptGenRandom patch (os/Vita/Cryptography.cpp).
# --wrap of the file calls libil2cpp's OS layer and class-library PAL make (os/Vita/FilePaths.cpp): device paths the
# class libraries joined onto the current directory ("app0:/ux0:data/x") are given back their own device, and rename
# replaces an existing file without removing it first.
# __sce_headroom: vitasdk's linker script leaves this much after the text segment for the SCE module data that
# vita-elf-create appends; without it the gap is whatever is left before the next 64 KiB boundary, and it can be
# too small ("Cannot allocate ... bytes for SCE data at end of segment 0").
set(RADICAL_IL2CPP_LINK_OPTIONS -Wl,--defsym,__sce_headroom=0x10000 -Wl,--gc-sections
  -Wl,--wrap=sceKernelCreateThread -Wl,--wrap=GC_register_my_thread -Wl,--wrap=sysconf -Wl,--wrap=arc4random_buf
  -Wl,--wrap=open -Wl,--wrap=stat -Wl,--wrap=lstat -Wl,--wrap=chmod -Wl,--wrap=unlink -Wl,--wrap=rename
  -Wl,--wrap=utime -Wl,--wrap=utimes -Wl,--wrap=access -Wl,--wrap=chdir -Wl,--wrap=mkdir -Wl,--wrap=rmdir
  -Wl,--wrap=opendir)
set(RADICAL_IL2CPP_SYSTEM_LIBS SceLibKernel_stub SceKernelThreadMgr_stub SceSysmem_stub SceIofilemgr_stub SceRtc_stub
  SceAppMgr_stub SceProcessmgr_stub)

# Radical Vita gate 1: Unity 6000.0.60f1's libil2cpp, Boehm GC and IL2CPP output built with vitasdk GCC.
#
#   cmake -S il2cpp-vita -B build -G Ninja -DUNITY_IL2CPP=<Editor/Data/il2cpp> -DGENERATED=<il2cpp C++ dir>
#         -DDATA=<il2cpp --data-folder output> [-DRADICAL_GC_INCREMENTAL=ON]
#
# Unity's sources are read in place from UNITY_IL2CPP (a local extraction of the editor); nothing of them is copied
# into this repo. tools/vita-il2cpp/build.sh drives this on green in the vitasdk Docker image.
cmake_minimum_required(VERSION 3.16)

if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  if(DEFINED ENV{VITASDK})
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "toolchain file")
  else()
    message(FATAL_ERROR "Please define VITASDK to point to your SDK path!")
  endif()
endif()

project(radical_il2cpp_vita C CXX ASM)
include("$ENV{VITASDK}/share/vita.cmake" REQUIRED)

set(UNITY_IL2CPP "" CACHE PATH "Unity's Editor/Data/il2cpp (libil2cpp and external/)")
set(GENERATED "" CACHE PATH "il2cpp.exe --convert-to-cpp output")
set(DATA "" CACHE PATH "il2cpp.exe --data-folder output (Metadata/global-metadata.dat, Resources/*.dat)")
set(TITLE_ID "RDCL00001" CACHE STRING "VPK title ID")
option(RADICAL_GC_INCREMENTAL "Boehm incremental mode with IL2CPP write barriers" OFF)
set(RADICAL_OPT "-O2" CACHE STRING "optimization flags for Unity's code and the generated code")
set(RADICAL_NEWLIB_HEAP_MB "32" CACHE STRING "newlib heap size in MB (libil2cpp's malloc; the GC heap is in its own memory blocks)")

foreach(v UNITY_IL2CPP GENERATED DATA)
  if(NOT ${v})
    message(FATAL_ERROR "${v} is not set")
  endif()
endforeach()

set(L ${UNITY_IL2CPP}/libil2cpp)
set(E ${UNITY_IL2CPP}/external)
set(V ${CMAKE_CURRENT_SOURCE_DIR})

# ---- Flags shared by everything that includes libil2cpp's headers ----
set(IL2CPP_DEFINES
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
  list(APPEND IL2CPP_DEFINES IL2CPP_ENABLE_WRITE_BARRIERS=1 IL2CPP_INCREMENTAL_TIME_SLICE=3)
endif()

set(IL2CPP_INCLUDES
  ${V}/config
  ${V}/baselib/Include
  ${E}/baselib/Include
  ${L}
  ${L}/pch
  ${E}/bdwgc/include
  ${E}/xxHash
  ${E}/zlib
  ${L}/os/ClassLibraryPAL/brotli/include
)

# Unity's code is compiled as is, so its warnings are not ours to fix.
set(UNITY_WARN -w)
# C# integer arithmetic wraps and IL2CPP emits it as plain signed C++ arithmetic, so signed overflow must be
# defined (-fwrapv; Unity's GNU toolchain passes -fno-strict-overflow). .NET floating point does no fused multiply-add.
set(COMMON_FLAGS ${RADICAL_OPT} -g -ffunction-sections -fdata-sections -fno-strict-aliasing -fno-strict-overflow -fwrapv
  -ffp-contract=off -fexceptions)
# C++ only: config/radical-prefix.h (Baselib's enum-size guard, see there).
set(PREFIX $<$<COMPILE_LANGUAGE:CXX>:-include ${V}/config/radical-prefix.h>)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_EXTENSIONS ON)

# ---- Boehm GC: Unity's single-file build plus our PS Vita platform hooks, as one translation unit ----
add_library(vita_gc STATIC ${V}/gc/vita_gc.c)
target_include_directories(vita_gc PRIVATE ${V}/gc ${V}/gc/shim ${E}/bdwgc/include ${E}/bdwgc)
# C11 atomics through GCC's builtins instead of libatomic_ops (ldrex/strex on ARMv7).
target_compile_definitions(vita_gc PRIVATE ${IL2CPP_DEFINES} GC_BUILTIN_ATOMIC)
target_compile_options(vita_gc PRIVATE ${COMMON_FLAGS} ${UNITY_WARN})

# ---- libil2cpp ----
file(GLOB_RECURSE LIBIL2CPP_SOURCES ${L}/*.cpp)
list(FILTER LIBIL2CPP_SOURCES EXCLUDE REGEX "/(os/Win32|os/WinRT|os/WindowsGames|os/OSX|os/Android|os/Emscripten|os/Linux|pch)/")
list(FILTER LIBIL2CPP_SOURCES EXCLUDE REGEX "/il2cpp-benchmark-support\\.cpp$")
file(GLOB_RECURSE BROTLI_SOURCES ${L}/os/ClassLibraryPAL/brotli/*.c)
file(GLOB ZLIB_SOURCES ${E}/zlib/*.c)
file(GLOB_RECURSE VITA_OS_SOURCES ${V}/os/*.cpp ${V}/baselib/src/*.cpp ${V}/baselib/src/*.c)

add_library(il2cpp_vm STATIC ${LIBIL2CPP_SOURCES} ${BROTLI_SOURCES} ${ZLIB_SOURCES} ${E}/xxHash/xxhash.c)
target_include_directories(il2cpp_vm PUBLIC ${IL2CPP_INCLUDES})
target_compile_definitions(il2cpp_vm PUBLIC ${IL2CPP_DEFINES})
target_compile_options(il2cpp_vm PRIVATE ${PREFIX} ${COMMON_FLAGS} ${UNITY_WARN})

add_library(il2cpp_vita_os STATIC ${VITA_OS_SOURCES})
target_include_directories(il2cpp_vita_os PRIVATE ${V}/os ${IL2CPP_INCLUDES})
target_compile_definitions(il2cpp_vita_os PRIVATE ${IL2CPP_DEFINES})
target_compile_options(il2cpp_vita_os PRIVATE ${PREFIX} ${COMMON_FLAGS} -Wall -Wno-unused-function)

# ---- IL2CPP's output for the test program ----
file(GLOB GENERATED_SOURCES ${GENERATED}/*.cpp ${GENERATED}/*.c)
add_library(il2cpp_generated STATIC ${GENERATED_SOURCES})
target_include_directories(il2cpp_generated PRIVATE ${IL2CPP_INCLUDES} ${GENERATED})
target_compile_definitions(il2cpp_generated PRIVATE ${IL2CPP_DEFINES})
target_compile_options(il2cpp_generated PRIVATE ${PREFIX} ${COMMON_FLAGS} ${UNITY_WARN})

# ---- The host: boots IL2CPP, provides the test's native functions ----
add_executable(radical_il2cpp_test ${V}/host/main.cpp ${V}/host/native_test.c ${V}/host/baselib_selftest.cpp)
target_include_directories(radical_il2cpp_test PRIVATE ${IL2CPP_INCLUDES})
target_compile_definitions(radical_il2cpp_test PRIVATE ${IL2CPP_DEFINES} RADICAL_HEAP_MB=${RADICAL_NEWLIB_HEAP_MB})
target_compile_options(radical_il2cpp_test PRIVATE ${PREFIX} -O2 -g -fexceptions -funwind-tables -Wall)

# --start-group: libil2cpp, the generated code, the OS layer and the GC call each other.
# --wrap=sceKernelCreateThread: every thread (pthread-embedded's too) is created with SCE_KERNEL_THREAD_ATTR_VM, so
# the collector can suspend it and read its registers (gc/vita_platform.inc).
# __sce_headroom: vitasdk's linker script leaves this much after the text segment for the SCE module data that
# vita-elf-create appends; without it the gap is whatever is left before the next 64 KiB boundary, and it can be
# too small ("Cannot allocate ... bytes for SCE data at end of segment 0").
target_link_options(radical_il2cpp_test PRIVATE -Wl,--defsym,__sce_headroom=0x10000 -Wl,--gc-sections -Wl,--wrap=sceKernelCreateThread -Wl,--wrap=GC_register_my_thread -Wl,--wrap=abort -Wl,-Map=${CMAKE_BINARY_DIR}/radical_il2cpp_test.map)
target_link_libraries(radical_il2cpp_test
  -Wl,--start-group il2cpp_generated il2cpp_vm il2cpp_vita_os vita_gc -Wl,--end-group
  stdc++ pthread m
  SceLibKernel_stub SceKernelThreadMgr_stub SceSysmem_stub SceIofilemgr_stub SceRtc_stub SceAppMgr_stub
  SceProcessmgr_stub
)

vita_create_self(eboot.bin radical_il2cpp_test UNSAFE)
# app0:/Data: everything il2cpp.exe wrote, the metadata and the class libraries' resources (exception texts).
file(GLOB_RECURSE DATA_FILES RELATIVE ${DATA} ${DATA}/*)
list(FILTER DATA_FILES EXCLUDE REGEX "(^|/)\\.")
set(VPK_FILES)
foreach(f ${DATA_FILES})
  list(APPEND VPK_FILES FILE ${DATA}/${f} Data/${f})
endforeach()
vita_create_vpk(radical_il2cpp_test.vpk ${TITLE_ID} eboot.bin
  VERSION "01.00"
  NAME "Radical IL2CPP test"
  ${VPK_FILES}
)

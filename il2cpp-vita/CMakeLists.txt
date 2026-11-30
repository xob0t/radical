# Radical Vita gate 1: Unity 6000.0.60f1's libil2cpp, Boehm GC and IL2CPP output built with vitasdk GCC.
#
#   cmake -S il2cpp-vita -B build -G Ninja -DUNITY_IL2CPP=<Editor/Data/il2cpp> -DGENERATED=<il2cpp C++ dir>
#         -DDATA=<il2cpp --data-folder output> [-DRADICAL_GC_INCREMENTAL=ON]
#
# Unity's sources are read in place from UNITY_IL2CPP (a local extraction of the editor); nothing of them is copied
# into this repo. tools/vita-il2cpp/build.sh drives this on green in the vitasdk Docker image. The libraries are
# defined in il2cpp.cmake, which a game's build (hosts/vita/game.cmake) shares.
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

set(GENERATED "" CACHE PATH "il2cpp.exe --convert-to-cpp output")
set(DATA "" CACHE PATH "il2cpp.exe --data-folder output (Metadata/global-metadata.dat, Resources/*.dat)")
set(TITLE_ID "RDCL00001" CACHE STRING "VPK title ID")
set(RADICAL_NEWLIB_HEAP_MB "32" CACHE STRING "newlib heap size in MB (libil2cpp's malloc; the GC heap is in its own memory blocks)")

foreach(v GENERATED DATA)
  if(NOT ${v})
    message(FATAL_ERROR "${v} is not set")
  endif()
endforeach()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_EXTENSIONS ON)

# libil2cpp, Boehm and our platform layer.
include(${CMAKE_CURRENT_SOURCE_DIR}/il2cpp.cmake)
set(V ${CMAKE_CURRENT_SOURCE_DIR})

# ---- IL2CPP's output for the test program ----
radical_il2cpp_generated(il2cpp_generated ${GENERATED})

# ---- The host: boots IL2CPP, provides the test's native functions ----
add_executable(radical_il2cpp_test ${V}/host/main.cpp ${V}/host/native_test.c ${V}/host/baselib_selftest.cpp)
target_include_directories(radical_il2cpp_test PRIVATE ${RADICAL_IL2CPP_INCLUDES})
target_compile_definitions(radical_il2cpp_test PRIVATE ${RADICAL_IL2CPP_DEFINES} RADICAL_HEAP_MB=${RADICAL_NEWLIB_HEAP_MB})
target_compile_options(radical_il2cpp_test PRIVATE ${RADICAL_IL2CPP_PREFIX} -O2 -g -fexceptions -funwind-tables -Wall)

# --start-group: libil2cpp, the generated code, the OS layer and the GC call each other.
target_link_options(radical_il2cpp_test PRIVATE ${RADICAL_IL2CPP_LINK_OPTIONS} -Wl,--wrap=abort
  -Wl,-Map=${CMAKE_BINARY_DIR}/radical_il2cpp_test.map)
target_link_libraries(radical_il2cpp_test
  -Wl,--start-group il2cpp_generated il2cpp_vm il2cpp_vita_os vita_gc -Wl,--end-group
  stdc++ pthread m
  ${RADICAL_IL2CPP_SYSTEM_LIBS}
)

# Safe, not UNSAFE: on a console the kernel refuses SCE_KERNEL_THREAD_ATTR_VM to an UNSAFE eboot (0x8002000E), and the
# GC stops threads with the ForVM calls, which need it (docs/vita-il2cpp.md, "On a console"). A safe eboot still loads
# ur0:data/libshacccg.suprx and reads and writes ux0:data and ux0:radical-data.
vita_create_self(eboot.bin radical_il2cpp_test)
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

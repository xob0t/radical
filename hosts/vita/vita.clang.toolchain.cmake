# CMake toolchain file for PS Vita using Clang + lld against a VitaSDK sysroot.
#
# Targets ARMv7-A Cortex-A9 NEON hard-float Thumb-2 (armv7a-none-eabihf) matching
# VitaSDK GCC's exact ABI (-fshort-enums, -fsigned-char, -mfloat-abi=hard, -mfpu=neon,
# -mthumb, -D__vita__), linking against VitaSDK's newlib, libstdc++, libgcc, CRT objects,
# and Sce*_stub libraries with ld.lld + hosts/vita/vita_lld.ld + --emit-relocs.

cmake_minimum_required(VERSION 3.20)

if(DEFINED CMAKE_CROSSCOMPILING)
  return()
endif()

if(CMAKE_TOOLCHAIN_FILE)
  # Suppress unused-variable warning.
endif()

set(CMAKE_SYSTEM_NAME Generic)
set(CMAKE_SYSTEM_VERSION 1)
set(CMAKE_SYSTEM_PROCESSOR "armv7-a")

if(NOT DEFINED VITASDK OR "${VITASDK}" STREQUAL "")
  if(DEFINED ENV{VITASDK} AND NOT "$ENV{VITASDK}" STREQUAL "")
    set(VITASDK "$ENV{VITASDK}")
  else()
    set(VITASDK "/usr/local/vitasdk")
  endif()
endif()
set(VITASDK "${VITASDK}" CACHE PATH "Path to Vita SDK root")
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES VITASDK CMAKE_LINKER)

if(NOT EXISTS "${VITASDK}/arm-vita-eabi/include")
  message(FATAL_ERROR "Cannot find Vita SDK sysroot at ${VITASDK}/arm-vita-eabi")
endif()

set(TOOL_OS_SUFFIX "")
if(CMAKE_HOST_WIN32)
  set(TOOL_OS_SUFFIX ".exe")
endif()

set(_VITA_SYSROOT "${VITASDK}/arm-vita-eabi")

# Auto-discover VitaSDK's GCC version directory for crtbegin/crtend/crti/crtn/libgcc and libstdc++ headers.
file(GLOB _VITA_GCC_DIRS LIST_DIRECTORIES true "${VITASDK}/lib/gcc/arm-vita-eabi/*")
list(SORT _VITA_GCC_DIRS)
list(REVERSE _VITA_GCC_DIRS)
set(_VITA_GCC_LIB "")
set(_VITA_GCC_VER "")
foreach(_dir IN LISTS _VITA_GCC_DIRS)
  if(IS_DIRECTORY "${_dir}" AND EXISTS "${_dir}/crtbegin.o")
    set(_VITA_GCC_LIB "${_dir}")
    get_filename_component(_VITA_GCC_VER "${_dir}" NAME)
    break()
  endif()
endforeach()
if(NOT _VITA_GCC_LIB)
  message(FATAL_ERROR "Could not locate VitaSDK GCC runtime directory under ${VITASDK}/lib/gcc/arm-vita-eabi")
endif()

set(_VITA_CXX_INC "${_VITA_SYSROOT}/include/c++/${_VITA_GCC_VER}")
if(NOT EXISTS "${_VITA_CXX_INC}")
  message(FATAL_ERROR "Could not locate VitaSDK libstdc++ headers at ${_VITA_CXX_INC}")
endif()

# Locate Clang / LLVM tools (honor user-provided cache paths first).
if(NOT CMAKE_C_COMPILER)
  find_program(_VITA_CLANG NAMES clang clang-19 clang-18 REQUIRED)
  set(CMAKE_C_COMPILER "${_VITA_CLANG}" CACHE FILEPATH "C compiler")
endif()
if(NOT CMAKE_CXX_COMPILER)
  find_program(_VITA_CLANGXX NAMES clang++ clang++-19 clang++-18 REQUIRED)
  set(CMAKE_CXX_COMPILER "${_VITA_CLANGXX}" CACHE FILEPATH "C++ compiler")
endif()
if(NOT CMAKE_ASM_COMPILER)
  set(CMAKE_ASM_COMPILER "${CMAKE_C_COMPILER}" CACHE FILEPATH "Assembler")
endif()
if(NOT CMAKE_AR)
  find_program(_VITA_LLVM_AR NAMES llvm-ar llvm-ar-19 llvm-ar-18 REQUIRED)
  set(CMAKE_AR "${_VITA_LLVM_AR}" CACHE FILEPATH "Archiver")
endif()
if(NOT CMAKE_RANLIB)
  find_program(_VITA_LLVM_RANLIB NAMES llvm-ranlib llvm-ranlib-19 llvm-ranlib-18 REQUIRED)
  set(CMAKE_RANLIB "${_VITA_LLVM_RANLIB}" CACHE FILEPATH "Ranlib")
endif()
if(NOT CMAKE_NM)
  find_program(_VITA_LLVM_NM NAMES llvm-nm llvm-nm-19 llvm-nm-18)
  if(_VITA_LLVM_NM)
    set(CMAKE_NM "${_VITA_LLVM_NM}" CACHE FILEPATH "nm")
  endif()
endif()
if(NOT CMAKE_OBJCOPY)
  find_program(_VITA_LLVM_OBJCOPY NAMES llvm-objcopy llvm-objcopy-19 llvm-objcopy-18)
  if(_VITA_LLVM_OBJCOPY)
    set(CMAKE_OBJCOPY "${_VITA_LLVM_OBJCOPY}" CACHE FILEPATH "objcopy")
  endif()
endif()
if(NOT CMAKE_OBJDUMP)
  find_program(_VITA_LLVM_OBJDUMP NAMES llvm-objdump llvm-objdump-19 llvm-objdump-18)
  if(_VITA_LLVM_OBJDUMP)
    set(CMAKE_OBJDUMP "${_VITA_LLVM_OBJDUMP}" CACHE FILEPATH "objdump")
  endif()
endif()
if(NOT CMAKE_STRIP)
  find_program(_VITA_LLVM_STRIP NAMES llvm-strip llvm-strip-19 llvm-strip-18)
  if(_VITA_LLVM_STRIP)
    set(CMAKE_STRIP "${_VITA_LLVM_STRIP}" CACHE FILEPATH "strip")
  endif()
endif()
if(NOT CMAKE_LINKER)
  find_program(_VITA_LLD NAMES ld.lld ld.lld-19 ld.lld-18 REQUIRED)
  set(CMAKE_LINKER "${_VITA_LLD}" CACHE FILEPATH "Linker")
endif()
set(_VITA_LLD "${CMAKE_LINKER}")

set(CMAKE_C_COMPILER_TARGET "armv7a-none-eabihf")
set(CMAKE_CXX_COMPILER_TARGET "armv7a-none-eabihf")
set(CMAKE_ASM_COMPILER_TARGET "armv7a-none-eabihf")

# VitaSDK post-link tools (still used for ELF -> VELF -> SELF -> VPK).
set(VITA_ELF_CREATE "${VITASDK}/bin/vita-elf-create${TOOL_OS_SUFFIX}" CACHE PATH "vita-elf-create")
set(VITA_ELF_EXPORT "${VITASDK}/bin/vita-elf-export${TOOL_OS_SUFFIX}" CACHE PATH "vita-elf-export")
set(VITA_LIBS_GEN   "${VITASDK}/bin/vita-libs-gen${TOOL_OS_SUFFIX}"   CACHE PATH "vita-libs-gen")
set(VITA_MAKE_FSELF "${VITASDK}/bin/vita-make-fself${TOOL_OS_SUFFIX}" CACHE PATH "vita-make-fself")
set(VITA_MKSFOEX    "${VITASDK}/bin/vita-mksfoex${TOOL_OS_SUFFIX}"    CACHE PATH "vita-mksfoex")
set(VITA_PACK_VPK   "${VITASDK}/bin/vita-pack-vpk${TOOL_OS_SUFFIX}"   CACHE PATH "vita-pack-vpk")

set(_VITA_LLD_SCRIPT "${CMAKE_CURRENT_LIST_DIR}/vita_lld.ld")
if(NOT EXISTS "${_VITA_LLD_SCRIPT}")
  message(FATAL_ERROR "Missing Vita LLD linker script: ${_VITA_LLD_SCRIPT}")
endif()

# Match VitaSDK GCC's ARMv7-A Cortex-A9 NEON hard-float Thumb-2 ABI:
# -fshort-enums and -fsigned-char match VitaSDK's prebuilt newlib/libstdc++/psp2 headers,
# and -femulated-tls matches VitaSDK GCC's --disable-tls (Vita has no native ELF PT_TLS).
set(_VITA_COMMON_FLAGS
  "-mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard -mthumb -fshort-enums -fsigned-char -femulated-tls -D__vita__ --sysroot=${_VITA_SYSROOT}"
)
set(_VITA_C_SYS_INCLUDES "-isystem ${_VITA_SYSROOT}/include")
set(_VITA_CXX_SYS_INCLUDES
  "-isystem ${_VITA_CXX_INC} -isystem ${_VITA_CXX_INC}/arm-vita-eabi -isystem ${_VITA_CXX_INC}/backward ${_VITA_C_SYS_INCLUDES}"
)

set(CMAKE_C_FLAGS_INIT   "${_VITA_COMMON_FLAGS} ${_VITA_C_SYS_INCLUDES}")
set(CMAKE_CXX_FLAGS_INIT "${_VITA_COMMON_FLAGS} ${_VITA_CXX_SYS_INCLUDES}")
set(CMAKE_ASM_FLAGS_INIT "-mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard -D__vita__ --sysroot=${_VITA_SYSROOT}")

set(CMAKE_C_FLAGS_RELEASE   "-O3 -DNDEBUG"            CACHE STRING "C Release flags")
set(CMAKE_CXX_FLAGS_RELEASE "-O3 -DNDEBUG"            CACHE STRING "C++ Release flags")
set(CMAKE_C_FLAGS_DEBUG     "-O0 -g -DDEBUG -D_DEBUG" CACHE STRING "C Debug flags")
set(CMAKE_CXX_FLAGS_DEBUG   "-O0 -g -DDEBUG -D_DEBUG" CACHE STRING "C++ Debug flags")

# VitaSDK's libstdc++ (__gxx_personality_v0) decodes R_ARM_TARGET2 entries in .ARM.extab
# as direct PC-relative pointers (matching GCC/GNU ld's arm-vita-eabi default). lld
# defaults to --target2=got-rel, which indirects through .got and crashes __cxa_type_match
# on the first thrown C++/managed exception.
set(CMAKE_EXE_LINKER_FLAGS_INIT
  "-fuse-ld=${_VITA_LLD} -nostdlib -Qunused-arguments -Wl,-T,${_VITA_LLD_SCRIPT} -Wl,-mllvm,-emulated-tls -Wl,--emit-relocs -Wl,--pic-veneer -Wl,--target2=rel -Wl,-z,nocopyreloc -Wl,-z,norelro -Wl,-z,nostart-stop-gc -L${_VITA_GCC_LIB} -L${_VITA_SYSROOT}/lib"
)

# Link executable rules mirroring arm-vita-eabi-gcc/g++ CRT start/end and default stub group.
set(_VITA_CRT_BEGIN
  "\"${_VITA_GCC_LIB}/crti.o\" \"${_VITA_GCC_LIB}/crtbegin.o\" \"${_VITA_SYSROOT}/lib/crt0.o\""
)
set(_VITA_CRT_END
  "\"${_VITA_GCC_LIB}/crtend.o\" \"${_VITA_GCC_LIB}/crtn.o\""
)
set(_VITA_DEFAULT_LIBS
  "-Wl,--start-group -lgcc -lc -lSceRtc_stub -lSceSysmem_stub -lSceKernelThreadMgr_stub -lSceKernelModulemgr_stub -lSceIofilemgr_stub -lSceProcessmgr_stub -lSceLibKernel_stub -lSceNet_stub -lSceNetCtl_stub -lSceSysmodule_stub -Wl,--end-group"
)

set(CMAKE_C_LINK_EXECUTABLE
  "<CMAKE_C_COMPILER> <FLAGS> <CMAKE_C_LINK_FLAGS> <LINK_FLAGS> ${_VITA_CRT_BEGIN} <OBJECTS> -o <TARGET> <LINK_LIBRARIES> -lm ${_VITA_DEFAULT_LIBS} ${_VITA_CRT_END}"
)
set(CMAKE_CXX_LINK_EXECUTABLE
  "<CMAKE_CXX_COMPILER> <FLAGS> <CMAKE_CXX_LINK_FLAGS> <LINK_FLAGS> ${_VITA_CRT_BEGIN} <OBJECTS> -o <TARGET> <LINK_LIBRARIES> -lstdc++ -lm ${_VITA_DEFAULT_LIBS} ${_VITA_CRT_END}"
)

set(VITA True)
set(BUILD_VITA True)
set(RADICAL_VITA_CLANG True)

set(CMAKE_FIND_ROOT_PATH "${VITASDK}/bin" "${_VITA_SYSROOT}" "${CMAKE_INSTALL_PREFIX}" "${CMAKE_INSTALL_PREFIX}/share")
set(CMAKE_SYSTEM_PREFIX_PATH ${CMAKE_FIND_ROOT_PATH})
set(CMAKE_INSTALL_PREFIX "${_VITA_SYSROOT}" CACHE PATH "default install path")
set(PKG_CONFIG_EXECUTABLE "${VITASDK}/bin/arm-vita-eabi-pkg-config" CACHE PATH "Path of pkg-config executable")

if(NOT CMAKE_FIND_ROOT_PATH_MODE_LIBRARY)
  set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
endif()
if(NOT CMAKE_FIND_ROOT_PATH_MODE_INCLUDE)
  set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
endif()
if(NOT CMAKE_FIND_ROOT_PATH_MODE_PACKAGE)
  set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
endif()

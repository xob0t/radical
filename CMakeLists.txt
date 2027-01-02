cmake_minimum_required(VERSION 3.20)
project(radical C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(RADICAL_LINUX_X64 FALSE)
if(CMAKE_SYSTEM_NAME STREQUAL "NintendoSwitch")
  set(RADICAL_SWITCH TRUE)
  add_compile_options(-fPIC)
  set(CMAKE_CXX_EXTENSIONS ON)  # newlib POSIX declarations including strdup
  enable_language(ASM)
elseif(NOT WIN32 AND NOT VITA)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
    set(RADICAL_LINUX_X64 TRUE)
  else()
    message(FATAL_ERROR
      "Unsupported target platform: system='${CMAKE_SYSTEM_NAME}' processor='${CMAKE_SYSTEM_PROCESSOR}'. "
      "Radical supports Windows x64, PS Vita (vitasdk), Nintendo Switch (devkitPro), and Linux x86_64.")
  endif()
endif()

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

# ---- Build caches shared by every checkout on the PC (docs/build.md) ----
# Settings: a -D cache variable, else the environment variable of the same name, else the local config's "build"
# object (docs/local-config.md), else the default. None of them changes what is built, only how fast.
set(_radical_build_cfg "")
if(DEFINED ENV{RADICAL_LOCAL_CONFIG})
  set(_radical_cfg_file "$ENV{RADICAL_LOCAL_CONFIG}")
elseif(CMAKE_HOST_WIN32)
  set(_radical_cfg_file "$ENV{LOCALAPPDATA}/radical/local.json")
elseif(DEFINED ENV{XDG_CONFIG_HOME})
  set(_radical_cfg_file "$ENV{XDG_CONFIG_HOME}/radical/local.json")
else()
  set(_radical_cfg_file "$ENV{HOME}/.config/radical/local.json")
endif()
if(EXISTS "${_radical_cfg_file}" AND NOT IS_DIRECTORY "${_radical_cfg_file}")
  file(READ "${_radical_cfg_file}" _radical_bom LIMIT 3 HEX)
  if(_radical_bom STREQUAL "efbbbf")
    file(READ "${_radical_cfg_file}" _radical_cfg OFFSET 3)
  else()
    file(READ "${_radical_cfg_file}" _radical_cfg)
  endif()
  string(JSON _radical_build_cfg ERROR_VARIABLE _radical_cfg_err GET "${_radical_cfg}" build)
  if(_radical_cfg_err)
    set(_radical_build_cfg "")
  endif()
endif()

# radical_build_setting(<NAME> <config key> <default> <out>): RADICAL_<NAME> from -D, the environment or the config.
# Paths may use %VAR%, $VAR, ${VAR} and a leading ~, as everywhere in the local config.
function(radical_build_setting name key default out)
  if(DEFINED ${name} AND NOT "${${name}}" STREQUAL "")
    set(v "${${name}}")
  elseif(DEFINED ENV{${name}} AND NOT "$ENV{${name}}" STREQUAL "")
    set(v "$ENV{${name}}")
  else()
    set(v "")
    if(_radical_build_cfg)
      string(JSON v ERROR_VARIABLE err GET "${_radical_build_cfg}" ${key})
      if(err)
        set(v "")
      endif()
    endif()
    if(v STREQUAL "")
      set(v "${default}")
    endif()
  endif()
  foreach(form "%([A-Za-z0-9_]+)%" "\\$\\{([A-Za-z0-9_]+)\\}" "\\$([A-Za-z0-9_]+)")
    while(v MATCHES "${form}")
      set(whole "${CMAKE_MATCH_0}")
      set(var "${CMAKE_MATCH_1}")
      if(NOT DEFINED ENV{${var}})
        message(WARNING "${name}: the environment variable ${var} isn't set; using the default")
        set(v "${default}")
        break()
      endif()
      string(REPLACE "${whole}" "$ENV{${var}}" v "${v}")
    endwhile()
  endforeach()
  if(v MATCHES "^~([/\\\\].*)?$")
    if(CMAKE_HOST_WIN32)
      string(REGEX REPLACE "^~" "$ENV{USERPROFILE}" v "${v}")
    else()
      string(REGEX REPLACE "^~" "$ENV{HOME}" v "${v}")
    endif()
  endif()
  string(TOLOWER "${v}" lower)
  if(lower MATCHES "^(off|0|no|false|none)$")
    set(v "off")
  elseif(IS_ABSOLUTE "${v}")
    file(TO_CMAKE_PATH "${v}" v)
  endif()
  set(${out} "${v}" PARENT_SCOPE)
endfunction()

if(CMAKE_HOST_WIN32)
  file(TO_CMAKE_PATH "$ENV{LOCALAPPDATA}/radical" _radical_cache_home)
elseif(DEFINED ENV{XDG_CACHE_HOME})
  set(_radical_cache_home "$ENV{XDG_CACHE_HOME}/radical")
else()
  set(_radical_cache_home "$ENV{HOME}/.cache/radical")
endif()

# Fetched libraries (FetchContent): each pinned repository and tag is fetched once per PC into the fetch cache and
# every later configure, in any checkout, uses that copy instead of cloning it again. radical_fetch_declare() takes
# FetchContent_Declare's arguments; the copy is made after the first checkout fetched it. Off on the Vita (its build
# host keeps its build folder, and with it the fetched sources).
radical_build_setting(RADICAL_FETCH_CACHE fetch_cache "${_radical_cache_home}/fetch" RADICAL_FETCH_CACHE_DIR)
if(RADICAL_FETCH_CACHE_DIR MATCHES "^([Oo][Nn]|1|auto)$")
  set(RADICAL_FETCH_CACHE_DIR "${_radical_cache_home}/fetch")
endif()
if(VITA OR RADICAL_FETCH_CACHE_DIR STREQUAL "off" OR CMAKE_VERSION VERSION_LESS 3.21)
  set(RADICAL_FETCH_CACHE_DIR "")
endif()
function(radical_fetch_declare name)
  include(FetchContent)
  FetchContent_Declare(${name} ${ARGN})
  cmake_parse_arguments(arg "" "GIT_REPOSITORY;GIT_TAG" "" ${ARGN})
  string(TOUPPER "${name}" up)
  if(NOT RADICAL_FETCH_CACHE_DIR OR NOT arg_GIT_REPOSITORY OR NOT arg_GIT_TAG OR DEFINED FETCHCONTENT_SOURCE_DIR_${up})
    return()
  endif()
  string(SHA256 key "${arg_GIT_REPOSITORY}\n${arg_GIT_TAG}\n")
  string(SUBSTRING "${key}" 0 16 key)
  set(shared "${RADICAL_FETCH_CACHE_DIR}/${name}-${key}")
  if(EXISTS "${shared}/.radical-fetch")
    set(FETCHCONTENT_SOURCE_DIR_${up} "${shared}" PARENT_SCOPE)
  else()
    set_property(GLOBAL APPEND PROPERTY RADICAL_FETCH_PUBLISH "${name}|${shared}")
  endif()
endfunction()
# Copies what this configure fetched into the fetch cache (without .git), published by a rename so a configure in
# another checkout sees a whole copy or none.
function(radical_fetch_publish)
  get_property(items GLOBAL PROPERTY RADICAL_FETCH_PUBLISH)
  foreach(item IN LISTS items)
    string(REPLACE "|" ";" item "${item}")
    list(GET item 0 name)
    list(GET item 1 shared)
    if(EXISTS "${shared}" OR NOT IS_DIRECTORY "${${name}_SOURCE_DIR}")
      continue()
    endif()
    string(RANDOM LENGTH 12 tag)
    set(tmp "${shared}.tmp-${tag}")
    file(COPY "${${name}_SOURCE_DIR}/" DESTINATION "${tmp}" PATTERN ".git" EXCLUDE)
    file(WRITE "${tmp}/.radical-fetch" "${name}\n")
    file(RENAME "${tmp}" "${shared}" RESULT failed NO_REPLACE)
    if(failed)
      file(REMOVE_RECURSE "${tmp}")  # another configure published it first
    endif()
  endforeach()
endfunction()

if(NOT VITA)
  # Paths in objects relative to the checkout (debug info, __FILE__): a build's objects are then the same in every
  # checkout, which a compiler cache shared by the checkouts relies on, and nothing in a binary names its checkout.
  add_compile_options("-ffile-prefix-map=${CMAKE_SOURCE_DIR}=.")

  # The compiler cache: ccache (the WinLibs toolchain has it beside gcc) when it is found, unless RADICAL_CCACHE is
  # off or a launcher was given (-DCMAKE_<LANG>_COMPILER_LAUNCHER). Its settings travel on its command line, so no
  # ccache.conf is needed: base_dir makes the checkout's paths relative (hits across checkouts), hash_dir=false
  # leaves the build folder out of the key (debug info names it only relative to the checkout, above).
  radical_build_setting(RADICAL_CCACHE ccache "${_radical_cache_home}/ccache" RADICAL_CCACHE_DIR)
  if(RADICAL_CCACHE_DIR MATCHES "^([Oo][Nn]|1|auto)$")
    set(RADICAL_CCACHE_DIR "${_radical_cache_home}/ccache")
  endif()
  radical_build_setting(RADICAL_CCACHE_GB ccache_gb 10 RADICAL_CCACHE_GB_VALUE)
  radical_build_setting(RADICAL_CCACHE_BASE_DIR ccache_base_dir "${CMAKE_SOURCE_DIR}" RADICAL_CCACHE_BASE)
  set(RADICAL_CCACHE_USED OFF)
  if(NOT RADICAL_CCACHE_DIR STREQUAL "off" AND NOT CMAKE_C_COMPILER_LAUNCHER AND NOT CMAKE_CXX_COMPILER_LAUNCHER)
    get_filename_component(_radical_cc_dir "${CMAKE_CXX_COMPILER}" DIRECTORY)
    find_program(RADICAL_CCACHE_PROGRAM ccache HINTS "${_radical_cc_dir}")
    if(RADICAL_CCACHE_PROGRAM AND EXISTS "${RADICAL_CCACHE_PROGRAM}")
      if(NOT RADICAL_CCACHE_GB_VALUE MATCHES "^[0-9]+(\\.[0-9]+)?$")
        set(RADICAL_CCACHE_GB_VALUE 10)
      endif()
      set(_radical_launcher "${RADICAL_CCACHE_PROGRAM}" "cache_dir=${RADICAL_CCACHE_DIR}"
          "base_dir=${RADICAL_CCACHE_BASE}" "hash_dir=false" "max_size=${RADICAL_CCACHE_GB_VALUE}G"
          "stats_log=${CMAKE_BINARY_DIR}/ccache-stats.log")
      set(CMAKE_C_COMPILER_LAUNCHER ${_radical_launcher})
      set(CMAKE_CXX_COMPILER_LAUNCHER ${_radical_launcher})
      set(RADICAL_CCACHE_USED ON)
      message(STATUS "ccache: ${RADICAL_CCACHE_DIR} (${RADICAL_CCACHE_GB_VALUE} GiB, base ${RADICAL_CCACHE_BASE})")
    endif()
  endif()
endif()

if(VITA)
  set(RADICAL_VITA_IS_CLANG FALSE)
  if(CMAKE_C_COMPILER_ID STREQUAL "Clang" OR CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    set(RADICAL_VITA_IS_CLANG TRUE)
  endif()
  # newlib hides POSIX and GNU declarations (fseeko, strnlen) under strict -std=c++17.
  add_compile_definitions(_GNU_SOURCE)
  enable_language(ASM)  # the icall thunks (runtime/scripting/stubs_arm.S)
  # Explicit Thumb-2 for C/C++ (matches vitasdk's --with-mode=thumb default; ~40% smaller .text and
  # faster than 32-bit ARM on Cortex-A9's 32 KiB L1 I-cache). Honor an explicit -marm override.
  if(NOT CMAKE_C_FLAGS MATCHES "(^| )-marm( |$)" AND NOT CMAKE_CXX_FLAGS MATCHES "(^| )-marm( |$)")
    if(NOT CMAKE_C_FLAGS MATCHES "(^| )-mthumb( |$)" AND NOT CMAKE_CXX_FLAGS MATCHES "(^| )-mthumb( |$)")
      add_compile_options($<$<OR:$<COMPILE_LANGUAGE:C>,$<COMPILE_LANGUAGE:CXX>>:-mthumb>)
    endif()
    set(_VITA_ISA_MODE "thumb")
  else()
    set(_VITA_ISA_MODE "arm")
  endif()
  # Explicit Cortex-A9 tuning and NEON FPU for C/C++ (matches vitasdk GCC's --with-arch=armv7-a
  # --with-tune=cortex-a9 --with-fpu=neon --with-float=hard defaults without triggering lto1's
  # -mcpu/-march conflict warning under -flto=auto). Honor explicit -mcpu=/-mtune= or -mfpu= overrides.
  if(NOT CMAKE_C_FLAGS MATCHES "(^| )-m(cpu|tune)=" AND NOT CMAKE_CXX_FLAGS MATCHES "(^| )-m(cpu|tune)=")
    if(RADICAL_VITA_IS_CLANG)
      add_compile_options($<$<OR:$<COMPILE_LANGUAGE:C>,$<COMPILE_LANGUAGE:CXX>>:-mcpu=cortex-a9>)
    else()
      add_compile_options($<$<OR:$<COMPILE_LANGUAGE:C>,$<COMPILE_LANGUAGE:CXX>>:-mtune=cortex-a9>)
    endif()
    set(_VITA_TUNE_MODE "cortex-a9")
  elseif(CMAKE_CXX_FLAGS MATCHES "(^| )-m(cpu|tune)=cortex-a9( |$)")
    set(_VITA_TUNE_MODE "cortex-a9")
  else()
    set(_VITA_TUNE_MODE "custom")
  endif()
  if(NOT CMAKE_C_FLAGS MATCHES "(^| )-mfpu=" AND NOT CMAKE_CXX_FLAGS MATCHES "(^| )-mfpu=")
    add_compile_options($<$<OR:$<COMPILE_LANGUAGE:C>,$<COMPILE_LANGUAGE:CXX>>:-mfpu=neon>)
    set(_VITA_FPU_MODE "neon")
  elseif(CMAKE_CXX_FLAGS MATCHES "(^| )-mfpu=neon( |$)")
    set(_VITA_FPU_MODE "neon")
  else()
    set(_VITA_FPU_MODE "custom")
  endif()
  # IEEE-754-preserving math codegen and dead-section granularity for C/C++:
  # -fno-math-errno -fno-trapping-math: eliminates vcmp+vmrs+bmi+b sqrtf errno branches on ARMv7
  # (Vita has no FP trap handlers and no libm errno consumers) while keeping full IEEE-754 rounding,
  # signed zeros, NaNs, and infinities (never -ffast-math / -funsafe-math-optimizations).
  # -ffunction-sections -fdata-sections: enables --gc-sections dead stripping across engine libs.
  foreach(_vita_flag IN ITEMS -fno-math-errno -fno-trapping-math -ffunction-sections -fdata-sections)
    add_compile_options($<$<OR:$<COMPILE_LANGUAGE:C>,$<COMPILE_LANGUAGE:CXX>>:${_vita_flag}>)
  endforeach()
  # Engine-only link-time optimization across Radical's C/C++ engine libraries. Generated game code
  # and the dn2cpp runtime stay out of LTO (-fno-lto in runtime/dn2cpp/dn2cpp_vita.cmake) so whole-
  # program LTO analysis cannot drop stores to write-only DN2CPP_GC_STATIC_ROOT globals that only
  # Boehm GC scans via __start_dn2cpp_roots..__stop_dn2cpp_roots, and so dn2cpp's -O2 / -fwrapv /
  # -fno-strict-aliasing flags never mix into the engine's LTO link.
  option(RADICAL_VITA_LTO "enable engine-only link-time optimization for Vita builds" ON)
  set(RADICAL_VITA_LTO_MODE "thin" CACHE STRING "Clang Vita LTO mode: thin (-flto=thin) or full (-flto)")
  set(RADICAL_VITA_LTO_FLAG "")
  if(RADICAL_VITA_LTO)
    if(RADICAL_VITA_IS_CLANG)
      if(RADICAL_VITA_LTO_MODE STREQUAL "full")
        set(RADICAL_VITA_LTO_FLAG "-flto")
      elseif(RADICAL_VITA_LTO_MODE STREQUAL "thin")
        set(RADICAL_VITA_LTO_FLAG "-flto=thin")
      else()
        message(FATAL_ERROR "RADICAL_VITA_LTO_MODE=${RADICAL_VITA_LTO_MODE}: expected 'thin' or 'full'")
      endif()
      find_program(_VITA_LLVM_AR NAMES llvm-ar llvm-ar-19 llvm-ar-18)
      find_program(_VITA_LLVM_RANLIB NAMES llvm-ranlib llvm-ranlib-19 llvm-ranlib-18)
      if(_VITA_LLVM_AR AND _VITA_LLVM_RANLIB)
        set(CMAKE_AR "${_VITA_LLVM_AR}" CACHE FILEPATH "" FORCE)
        set(CMAKE_RANLIB "${_VITA_LLVM_RANLIB}" CACHE FILEPATH "" FORCE)
        add_compile_options($<$<OR:$<COMPILE_LANGUAGE:C>,$<COMPILE_LANGUAGE:CXX>>:${RADICAL_VITA_LTO_FLAG}>)
      else()
        message(WARNING "RADICAL_VITA_LTO=ON with Clang but llvm-ar/llvm-ranlib not found; disabling LTO")
        set(RADICAL_VITA_LTO OFF CACHE BOOL "" FORCE)
        set(RADICAL_VITA_LTO_FLAG "")
      endif()
    else()
      find_program(_VITA_GCC_AR NAMES arm-vita-eabi-gcc-ar HINTS "${VITASDK}/bin")
      find_program(_VITA_GCC_RANLIB NAMES arm-vita-eabi-gcc-ranlib HINTS "${VITASDK}/bin")
      if(_VITA_GCC_AR AND _VITA_GCC_RANLIB)
        set(RADICAL_VITA_LTO_FLAG "-flto=auto")
        set(CMAKE_AR "${_VITA_GCC_AR}" CACHE PATH "" FORCE)
        set(CMAKE_RANLIB "${_VITA_GCC_RANLIB}" CACHE PATH "" FORCE)
        add_compile_options($<$<OR:$<COMPILE_LANGUAGE:C>,$<COMPILE_LANGUAGE:CXX>>:${RADICAL_VITA_LTO_FLAG}>)
      else()
        message(WARNING "RADICAL_VITA_LTO=ON but arm-vita-eabi-gcc-ar/ranlib not found; disabling LTO")
        set(RADICAL_VITA_LTO OFF CACHE BOOL "" FORCE)
      endif()
    endif()
  endif()
  message(STATUS "Radical Vita codegen: compiler=${CMAKE_CXX_COMPILER_ID}, isa=${_VITA_ISA_MODE}, tune=${_VITA_TUNE_MODE}, fpu=${_VITA_FPU_MODE}, math=no-errno+no-trapping, LTO=${RADICAL_VITA_LTO} (${RADICAL_VITA_LTO_FLAG}; engine-only, dn2cpp/generated uses -fno-lto)")
  # A game's code from dn2cpp (hosts/vita/game.cmake) instead of the engine probes: the folder the recovered
  # pipeline's armv7 package stage wrote (tools/recovered/build.py --arch armv7; docs/vita-game.md).
  set(RADICAL_VITA_GAME "" CACHE PATH "a game package (cpp/, radical-game.txt) to build into a VPK")
  # Prebuild the open-source engine SDK archives once (without game code), or link a game against a prebuilt SDK.
  option(RADICAL_VITA_ENGINE_SDK "build and stage prebuilt open-source Radical Vita engine SDK archives" OFF)
  set(RADICAL_VITA_PREBUILT_ENGINE_SDK "" CACHE PATH "optional path to a prebuilt Radical Vita engine SDK directory")
endif()

if(VITA AND RADICAL_VITA_PREBUILT_ENGINE_SDK)
  if(NOT RADICAL_VITA_GAME)
    message(FATAL_ERROR "RADICAL_VITA_PREBUILT_ENGINE_SDK requires RADICAL_VITA_GAME")
  endif()
  include(hosts/vita/game.cmake)
  return()
endif()

if(NOT VITA OR RADICAL_VITA_GAME OR RADICAL_VITA_ENGINE_SDK)
  include(FetchContent)
  radical_fetch_declare(tlsf
    GIT_REPOSITORY https://github.com/mattconte/tlsf.git
    GIT_TAG 0f69696bfa0b38b4fcb944110e8529dabf66c1cd)
  FetchContent_MakeAvailable(tlsf)
  add_library(radical_tlsf STATIC ${tlsf_SOURCE_DIR}/tlsf.c)
  target_include_directories(radical_tlsf PUBLIC ${tlsf_SOURCE_DIR})
  target_compile_definitions(radical_tlsf PUBLIC TLSF_USED_SIZE_SUPPORT=1)
endif()

# Engine threads that never run managed code (core/native_thread.h): the audio library's and the
# texture pack loader's. On the Vita they aren't VM threads, so every Vita link with this library
# wraps sceKernelCreateThread (hosts/vita/vita.cmake, runtime/dn2cpp/dn2cpp_vita.cmake).
add_library(radical_native_thread STATIC runtime/core/native_thread.cpp)
target_include_directories(radical_native_thread PUBLIC runtime)
target_compile_options(radical_native_thread PRIVATE -Wall -Wextra)
find_package(Threads REQUIRED)
target_link_libraries(radical_native_thread PUBLIC Threads::Threads)

# Logging (core/log.h): shared static library so the engine, CLI tools, and standalone tests compile it once.
add_library(radical_log STATIC runtime/core/log.cpp)
target_include_directories(radical_log PUBLIC runtime)
target_compile_options(radical_log PRIVATE -Wall -Wextra)
target_link_libraries(radical_log PUBLIC radical_native_thread)

# The serialized-file loader and its dump tool. Kept in its own file so it can grow on its own.
include(runtime/serialize/serialize.cmake OPTIONAL)

# The engine, shared by every host. An OBJECT library, so icall registrations in files nothing
# else references still get linked.
add_library(radical_runtime OBJECT
  runtime/core/language.cpp
  runtime/core/frame_workers.cpp
  runtime/core/object.cpp
  runtime/core/sha256.cpp
  runtime/core/data_pack_check.cpp
  runtime/core/profile.cpp
  runtime/scripting/il2cpp_api.cpp
  runtime/scripting/managed.cpp
  runtime/scripting/icalls.cpp
  runtime/scripting/abi.cpp
  runtime/scripting/gc.cpp
  runtime/player/bench.cpp
  runtime/player/player.cpp
  runtime/player/coroutines.cpp
  runtime/player/director.cpp
  runtime/player/scene.cpp
  runtime/player/first_use.cpp
  runtime/player/player_loop.cpp
  runtime/player/runtime_init.cpp
  runtime/player/report.cpp
  runtime/player/test_calls.cpp
  runtime/player/stats.cpp
  runtime/player/frame_record.cpp
  runtime/player/state_hash.cpp
  runtime/player/state_hash_core.cpp
  runtime/bindings/core.cpp
  runtime/bindings/jobs_burst.cpp
  runtime/bindings/playables.cpp
  runtime/bindings/camera.cpp
  runtime/bindings/box_collider.cpp
  runtime/bindings/application.cpp
  runtime/bindings/assetbundle.cpp
  runtime/bindings/json_utility.cpp
  runtime/bindings/math.cpp
  runtime/core/unity_math.cpp
)
if(WIN32)
  # Win64-only: the icall thunks (x86-64 machine code and SEH-annotated asm).
  # trace.cpp reads the thunks' saved Win64 argument registers, so it is Win64-only too.
  target_sources(radical_runtime PRIVATE runtime/scripting/stubs_win64.cpp runtime/scripting/trace.cpp
                 runtime/core/platform_win32.cpp runtime/core/trophy_win32.cpp)
elseif(VITA)
  # 32-bit ARM icall thunks that carry the icall's index (no trace: trace.cpp reads Win64 registers).
  target_sources(radical_runtime PRIVATE runtime/core/platform_vita.cpp runtime/core/trophy_vita.cpp
                 runtime/core/kernel_objects_vita.cpp
                 runtime/scripting/stubs_arm.cpp runtime/scripting/stubs_arm.S)
  if(RADICAL_VITA_LTO)
    # stubs_arm.S branches directly to radical_arm_stub_called / radical_arm_icall_entered.
    # kernel_objects_vita.cpp defines --wrap symbols, which LTO objects don't take reliably.
    set_source_files_properties(runtime/scripting/stubs_arm.cpp runtime/core/kernel_objects_vita.cpp
                                PROPERTIES COMPILE_OPTIONS -fno-lto)
  endif()
  # Every Vita link of the engine counts the kernel objects the process makes (core/kernel_objects.h).
  set(_RADICAL_KERNEL_OBJECT_WRAPS)
  foreach(fn sceKernelCreateSema sceKernelDeleteSema sceKernelCreateMutex sceKernelDeleteMutex
             sceKernelCreateEventFlag sceKernelDeleteEventFlag pthread_mutex_init pthread_mutex_destroy
             pthread_cond_init pthread_cond_destroy sem_init sem_destroy)
    list(APPEND _RADICAL_KERNEL_OBJECT_WRAPS "-Wl,--wrap=${fn}")
  endforeach()
  target_link_options(radical_runtime INTERFACE ${_RADICAL_KERNEL_OBJECT_WRAPS})
elseif(RADICAL_SWITCH)
  target_sources(radical_runtime PRIVATE runtime/core/platform_switch.cpp runtime/core/trophy_win32.cpp
                 runtime/scripting/stubs_aarch64.cpp runtime/scripting/thunks_aarch64.S)
elseif(RADICAL_LINUX_X64)
  # Linux x86-64: POSIX platform layer, PC trophy stub, and System V AMD64 icall thunks.
  target_sources(radical_runtime PRIVATE runtime/core/platform_posix.cpp runtime/core/trophy_win32.cpp
                 runtime/scripting/stubs_sysv_x64.cpp)
endif()
target_include_directories(radical_runtime PUBLIC runtime)
if(WIN32)
  target_link_libraries(radical_runtime PUBLIC psapi)  # GetProcessMemoryInfo (player/stats)
elseif(RADICAL_LINUX_X64)
  target_link_libraries(radical_runtime PUBLIC ${CMAKE_DL_LIBS})
endif()
target_compile_options(radical_runtime PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(radical_runtime PUBLIC radical_log radical_native_thread)

# Float sin, cos, atan2, pow ... with the same bits on every platform (core/det_math.h): the engine's simulation and
# its Box2D call them instead of the C library's, whose last bits differ between MinGW, glibc and the Vita's newlib.
# Its own library so Box2D (runtime/physics2d/physics2d.cmake) and the unit tests link it too; no contraction into
# fused multiply-adds, which round differently.
add_library(radical_det_math STATIC runtime/core/det_math.cpp)
target_include_directories(radical_det_math PRIVATE runtime)
target_compile_options(radical_det_math PRIVATE -Wall -Wextra -ffp-contract=off)
target_link_libraries(radical_runtime PUBLIC radical_det_math)

# Areas that grow on their own add their sources here with target_sources(radical_runtime ...).
include(runtime/assets/assets.cmake OPTIONAL)   # loaded scenes and assets, Resources, prefs
include(runtime/render/render.cmake OPTIONAL)   # window, gfx device, render objects, drawing
include(runtime/input/input.cmake OPTIONAL)     # input, frame pacing, screen and window behaviour
include(runtime/audio/audio.cmake OPTIONAL)     # FSB5 decoding, the mixer, outputs, audio icalls
include(runtime/animation/animation.cmake OPTIONAL)  # the Animator: clips, state machines, events
include(runtime/physics2d/physics2d.cmake OPTIONAL)  # Physics2D over Box2D, its icalls
option(RADICAL_NAVMESH "Read and query baked Unity NavMesh tiles with Detour" OFF)
if(NOT VITA OR RADICAL_NAVMESH)
  include(runtime/navigation/navigation.cmake)
endif()
option(RADICAL_PHYSICS3D "Build the PhysX backend and enable 3D physics support" OFF)
if(RADICAL_PHYSICS3D)
  add_subdirectory(runtime/physics3d EXCLUDE_FROM_ALL)
  # Consumers that construct BoxCollider must see the same optional material field.
  target_compile_definitions(radical_runtime PUBLIC RADICAL_PHYSICS3D)
  target_sources(radical_runtime PRIVATE
    runtime/physics3d/character_joint.cpp
    runtime/bindings/character_joint.cpp
    runtime/physics3d/load.cpp
    runtime/physics3d/rigidbody.cpp
    runtime/physics3d/world.cpp
    runtime/bindings/rigidbody.cpp
    runtime/bindings/physics3d.cpp
    runtime/bindings/physics3d_queries.cpp)
  target_link_libraries(radical_runtime PUBLIC radical_physics3d)
endif()
include(runtime/particles/particles.cmake OPTIONAL)  # ParticleSystem: simulation, drawing, icalls
include(runtime/text/text.cmake OPTIONAL)       # legacy text: Font, TextGenerator

# Diagnostic probes (--probe, RADICAL_RENDER_PROBE, synthetic texture-pack checks): kept out of
# radical_runtime so Vita game VPKs and unit tests do not compile or link them.
add_library(radical_probes STATIC EXCLUDE_FROM_ALL
  runtime/player/probe.cpp
  runtime/player/probe_texture_pack.cpp
  runtime/player/probe_wrappers.cpp
  runtime/render/probe.cpp
  runtime/render/texture_pack_check.cpp
)
target_include_directories(radical_probes PRIVATE runtime)
if(RADICAL_PHYSICS3D)
  # The probes and runtime share Transform's inline change tracking.
  target_compile_definitions(radical_probes PRIVATE RADICAL_PHYSICS3D)
endif()
target_link_libraries(radical_probes PRIVATE radical_serialize radical_lz4 radical_xxhash)
target_compile_options(radical_probes PRIVATE -Wall -Wextra -Wno-unused-parameter)

if(WIN32 OR RADICAL_LINUX_X64)
  option(RADICAL_READ_ORDER_TRACE "Enable desktop serialized read-order recording" OFF)
  if(RADICAL_READ_ORDER_TRACE)
    set_property(SOURCE runtime/serialize/serialized_file.cpp hosts/common/host_common.cpp
                 tests/serialize/read_cache_test.cpp APPEND PROPERTY COMPILE_DEFINITIONS RADICAL_READ_ORDER_TRACE)
  endif()
  # Stamp a SHA-256 digest of the shader-pipeline sources into radical (--shader-sources-digest) so
  # tools/recovered/precompile_shaders.py can verify exe freshness directly instead of comparing file mtimes.
  # Must match tools/recovered/precompile_shaders.py:SHADER_SOURCE_FILES and shader_sources_digest().
  set(_radical_shader_sources
    "runtime/gfx/gxm/shader_cache.h"
    "runtime/gfx/gxm/shader_cache.cpp"
    "runtime/gfx/gxm/shader_compiler.cpp"
    "runtime/render/builtin_cg.cpp"
    "runtime/render/program_source.h"
    "runtime/render/program_source.cpp"
    "runtime/render/shader.h"
    "runtime/render/shader.cpp"
    "hosts/common/host_common.cpp"
  )
  set(_radical_shader_digest_input "")
  foreach(_rel IN LISTS _radical_shader_sources)
    set(_abs "${CMAKE_SOURCE_DIR}/${_rel}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_abs}")
    file(SHA256 "${_abs}" _fsha)
    string(APPEND _radical_shader_digest_input "${_rel}\n${_fsha}\n")
  endforeach()
  string(SHA256 RADICAL_SHADER_SOURCES_DIGEST "${_radical_shader_digest_input}")
  set(_radical_shader_digest_h "${CMAKE_BINARY_DIR}/generated/shader_sources_digest.h")
  set(_radical_shader_digest_content
    "#pragma once\n#define RADICAL_SHADER_SOURCES_DIGEST \"${RADICAL_SHADER_SOURCES_DIGEST}\"\n")
  set(_radical_shader_digest_old "")
  if(EXISTS "${_radical_shader_digest_h}")
    file(READ "${_radical_shader_digest_h}" _radical_shader_digest_old)
  endif()
  if(NOT _radical_shader_digest_old STREQUAL _radical_shader_digest_content)
    file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/generated")
    file(WRITE "${_radical_shader_digest_h}" "${_radical_shader_digest_content}")
  endif()

  # The PC/Linux host: runs the game's own GameAssembly.dll (Windows) or GameAssembly.so (Linux).
  if(WIN32)
    add_executable(radical hosts/pc/main.cpp hosts/common/host_common.cpp)
    target_include_directories(radical PRIVATE hosts "${CMAKE_BINARY_DIR}/generated")
    target_link_libraries(radical PRIVATE radical_runtime radical_probes bcrypt)
    target_link_options(radical PRIVATE -static -municode)
  else()
    add_executable(radical hosts/linux/main.cpp hosts/common/host_common.cpp)
    target_include_directories(radical PRIVATE hosts "${CMAKE_BINARY_DIR}/generated")
    target_link_libraries(radical PRIVATE radical_runtime radical_probes ${CMAKE_DL_LIBS})
  endif()
  target_compile_options(radical PRIVATE -Wall -Wextra -Wno-unused-parameter)
  # Unit tests of pure engine code (ctest --test-dir build).
  enable_testing()

  # Consolidated native test runners: share the heavy link once per suite instead of linking ~188
  # separate executables (~57 GiB on Windows MinGW). Each CTest case still executes in its own OS
  # process via `<runner> --run <name> [args...]`. Tests with special compile/link flags, global
  # operator new overrides, argv[0] self-spawning, mocked engine symbols, or direct binary callers
  # opt out via STANDALONE.
  add_executable(radical_runtime_tests tests/common/test_runner_main.cpp)
  target_link_libraries(radical_runtime_tests PRIVATE radical_runtime radical_det_math)
  target_include_directories(radical_runtime_tests PRIVATE tests/common)
  target_compile_options(radical_runtime_tests PRIVATE -Wall -Wextra -Werror=return-type)
  if(WIN32)
    target_link_options(radical_runtime_tests PRIVATE -static)
  endif()

  add_executable(radical_core_tests tests/common/test_runner_main.cpp)
  target_link_libraries(radical_core_tests PRIVATE radical_det_math)
  target_include_directories(radical_core_tests PRIVATE runtime tests/common)
  target_compile_options(radical_core_tests PRIVATE -Wall -Wextra -Werror=return-type)
  if(WIN32)
    target_link_options(radical_core_tests PRIVATE -static)
  endif()

  function(radical_add_test name)
    cmake_parse_arguments(ARG
      "RUNTIME;BUILD_DIR;NO_DEFAULT_WARNINGS;NO_DEFAULT_INCLUDES;GPU;STANDALONE"
      "TARGET"
      "SOURCES;LIBS;INCLUDES;DEFINES;COMPILE_OPTIONS;LABELS"
      ${ARGN})
    if(ARG_GPU AND NOT RADICAL_HAS_GPU)
      return()
    endif()
    if(ARG_STANDALONE)
      set(tgt "${ARG_TARGET}")
      if(NOT tgt)
        set(tgt "radical_${name}_test")
      endif()
      add_executable(${tgt} ${ARG_SOURCES})
      target_link_libraries(${tgt} PRIVATE radical_det_math)  # core/unity_math.h's inline functions call it
      if(ARG_RUNTIME)
        target_link_libraries(${tgt} PRIVATE radical_runtime)
      endif()
      if(NOT ARG_NO_DEFAULT_INCLUDES)
        if(NOT ARG_RUNTIME)
          target_include_directories(${tgt} PRIVATE runtime)
        endif()
        target_include_directories(${tgt} PRIVATE tests/common)
      endif()
      if(ARG_INCLUDES)
        target_include_directories(${tgt} PRIVATE ${ARG_INCLUDES})
      endif()
      if(ARG_LIBS)
        target_link_libraries(${tgt} PRIVATE ${ARG_LIBS})
      endif()
      if(ARG_DEFINES)
        target_compile_definitions(${tgt} PRIVATE ${ARG_DEFINES})
      endif()
      if(NOT ARG_NO_DEFAULT_WARNINGS)
        target_compile_options(${tgt} PRIVATE -Wall -Wextra)
      endif()
      if(ARG_COMPILE_OPTIONS)
        target_compile_options(${tgt} PRIVATE ${ARG_COMPILE_OPTIONS})
      endif()
      if(WIN32)
        target_link_options(${tgt} PRIVATE -static)
      endif()
      set(_cmd ${tgt})
    else()
      if(ARG_NO_DEFAULT_WARNINGS OR ARG_NO_DEFAULT_INCLUDES OR ARG_TARGET)
        message(FATAL_ERROR "radical_add_test(${name}): NO_DEFAULT_WARNINGS/NO_DEFAULT_INCLUDES/TARGET require STANDALONE")
      endif()
      if(ARG_RUNTIME)
        set(runner radical_runtime_tests)
      else()
        set(runner radical_core_tests)
      endif()
      list(GET ARG_SOURCES 0 _primary_src)
      get_target_property(_existing_srcs ${runner} SOURCES)
      if(_primary_src IN_LIST _existing_srcs)
        message(FATAL_ERROR "radical_add_test(${name}): primary source '${_primary_src}' is already registered in ${runner}; pass STANDALONE")
      endif()
      set_property(SOURCE "${_primary_src}" APPEND PROPERTY COMPILE_DEFINITIONS "RADICAL_TEST_RUNNER_NAME=\"${name}\"")
      foreach(_s IN LISTS ARG_SOURCES)
        set(_is_new FALSE)
        if(NOT _s IN_LIST _existing_srcs)
          target_sources(${runner} PRIVATE "${_s}")
          list(APPEND _existing_srcs "${_s}")
          set(_is_new TRUE)
        endif()
        if(_is_new AND (_s STREQUAL "${_primary_src}" OR _s MATCHES "^tests/"))
          if(ARG_INCLUDES)
            foreach(_inc IN LISTS ARG_INCLUDES)
              if(IS_ABSOLUTE "${_inc}")
                set(_abs_inc "${_inc}")
              else()
                set(_abs_inc "${CMAKE_CURRENT_SOURCE_DIR}/${_inc}")
              endif()
              set_property(SOURCE "${_s}" APPEND PROPERTY INCLUDE_DIRECTORIES "${_abs_inc}")
            endforeach()
          endif()
          if(ARG_DEFINES)
            set_property(SOURCE "${_s}" APPEND PROPERTY COMPILE_DEFINITIONS ${ARG_DEFINES})
          endif()
          if(ARG_COMPILE_OPTIONS)
            set_property(SOURCE "${_s}" APPEND PROPERTY COMPILE_OPTIONS ${ARG_COMPILE_OPTIONS})
          endif()
        endif()
      endforeach()
      if(ARG_LIBS)
        target_link_libraries(${runner} PRIVATE ${ARG_LIBS})
      endif()
      set(_cmd ${runner} --run ${name})
    endif()
    if(ARG_BUILD_DIR)
      add_test(NAME ${name} COMMAND ${_cmd} WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
    else()
      add_test(NAME ${name} COMMAND ${_cmd})
    endif()
    if(ARG_LABELS)
      set_tests_properties(${name} PROPERTIES LABELS "${ARG_LABELS}")
    endif()
  endfunction()

  radical_add_test(language SOURCES tests/core/language_test.cpp runtime/core/language.cpp)
  radical_add_test(env_switch SOURCES tests/core/env_switch_test.cpp)
  radical_add_test(data_pack_check SOURCES tests/core/data_pack_check_test.cpp runtime/core/data_pack_check.cpp)
  radical_add_test(abi SOURCES tests/scripting/abi_test.cpp runtime/scripting/abi.cpp)
  radical_add_test(gc_rules SOURCES tests/scripting/gc_rules_test.cpp)
  # Other threads' log messages, queued for the main thread to deliver: under load, with handlers changing.
  radical_add_test(worker_log_queue SOURCES tests/scripting/worker_log_queue_test.cpp)
  # The pure-C pieces of dn2cpp's PS Vita GC platform layer (runtime/dn2cpp/gc): stop-the-world flag and heap arena.
  radical_add_test(vita_heap SOURCES tests/core/vita_heap_test.cpp LIBS radical_tlsf INCLUDES hosts/vita)
  radical_add_test(vita_power_tick SOURCES tests/core/vita_power_tick_test.cpp INCLUDES hosts/vita)
  radical_add_test(oom_handler SOURCES tests/core/oom_handler_test.cpp)
  radical_add_test(vita_gc SOURCES tests/dn2cpp/vita_gc_test.cpp)
  # The missed-barrier check (runtime/dn2cpp/gc/barrier_verify.inc) on upstream bdwgc, built as PC dn2cpp builds
  # build it (runtime/dn2cpp/dn2cpp_gc_pc.c). Needs a dn2cpp checkout for bdwgc (work/dn2cpp by default).
  set(RADICAL_TEST_DN2CPP_ROOT "${CMAKE_SOURCE_DIR}/work/dn2cpp" CACHE PATH "dn2cpp checkout for the GC tests")
  if(EXISTS "${RADICAL_TEST_DN2CPP_ROOT}/third_party/bdwgc-upstream/extra/gc.c")
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_FOUND AND EXISTS "${CMAKE_SOURCE_DIR}/tools/dn2cpp-radical/dn2cpp-radical.patch")
      set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${CMAKE_SOURCE_DIR}/tools/recovered/vita.py"
        "${CMAKE_SOURCE_DIR}/tools/dn2cpp-radical/dn2cpp-radical.patch"
        "${CMAKE_SOURCE_DIR}/tools/dn2cpp-radical/stage_bdwgc.py")
      set(_staged_bdwgc_root "${CMAKE_BINARY_DIR}/test-bdwgc")
      execute_process(
        COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_SOURCE_DIR}/tools/dn2cpp-radical/stage_bdwgc.py"
          --dn2cpp "${RADICAL_TEST_DN2CPP_ROOT}"
          --patch "${CMAKE_SOURCE_DIR}/tools/dn2cpp-radical/dn2cpp-radical.patch"
          --out "${_staged_bdwgc_root}"
        RESULT_VARIABLE _stage_bdwgc_rc)
      # A failed restage can leave an older gc.c in the build directory.
      if(NOT _stage_bdwgc_rc STREQUAL "0")
        message(FATAL_ERROR "stage_bdwgc.py failed (${_stage_bdwgc_rc}) for ${RADICAL_TEST_DN2CPP_ROOT}")
      endif()
      set(_bdwgc "${_staged_bdwgc_root}/third_party/bdwgc-upstream")
      if(NOT EXISTS "${_bdwgc}/extra/gc.c")
        message(FATAL_ERROR "stage_bdwgc.py did not produce ${_bdwgc}/extra/gc.c")
      endif()
    else()
      set(_bdwgc "${RADICAL_TEST_DN2CPP_ROOT}/third_party/bdwgc-upstream")
    endif()
    set(_test_bdwgc_defines GC_THREADS GC_BUILTIN_ATOMIC NO_EXECUTE_PERMISSION MANUAL_VDB GC_NOT_DLL)
    # Compile upstream bdwgc (dn2cpp_gc_pc.c) once for the standard PC GC test configuration with -O1 -fno-lto
    # instead of re-compiling it per test target or setting directory-scoped properties on the source file.
    add_library(radical_test_dn2cpp_gc STATIC runtime/dn2cpp/dn2cpp_gc_pc.c)
    target_include_directories(radical_test_dn2cpp_gc PUBLIC runtime/dn2cpp "${_bdwgc}/include" PRIVATE "${_bdwgc}")
    target_compile_definitions(radical_test_dn2cpp_gc PUBLIC ${_test_bdwgc_defines})
    target_compile_options(radical_test_dn2cpp_gc PRIVATE -O1 -fno-lto)
    radical_add_test(gc_verify
      SOURCES tests/dn2cpp/gc_verify_test.c
      NO_DEFAULT_INCLUDES NO_DEFAULT_WARNINGS STANDALONE
      LIBS radical_test_dn2cpp_gc
      COMPILE_OPTIONS -O1)
    # Forced-GC root survival test under engine-only LTO: the driver compiles and links with -flto=auto
    # while the TU holding write-only collector-scanned static roots (and Boehm GC) compiles with
    # -fno-lto, mirroring Radical's Vita eboot LTO split.
    if(WIN32)
      set(_lto_gc_lib radical_test_dn2cpp_gc)
    else()
      add_library(radical_test_dn2cpp_gc_lto STATIC runtime/dn2cpp/dn2cpp_gc_pc.c)
      target_include_directories(radical_test_dn2cpp_gc_lto PUBLIC runtime/dn2cpp "${_bdwgc}/include" PRIVATE "${_bdwgc}")
      target_compile_definitions(radical_test_dn2cpp_gc_lto PUBLIC ${_test_bdwgc_defines} GC_DONT_REGISTER_MAIN_STATIC_DATA)
      target_compile_options(radical_test_dn2cpp_gc_lto PRIVATE -O1 -fno-lto)
      set(_lto_gc_lib radical_test_dn2cpp_gc_lto)
    endif()
    radical_add_test(lto_gc_root
      SOURCES tests/dn2cpp/lto_gc_root_test.cpp tests/dn2cpp/lto_gc_root_static.cpp
      NO_DEFAULT_INCLUDES NO_DEFAULT_WARNINGS STANDALONE
      LIBS ${_lto_gc_lib} Threads::Threads)
    set_source_files_properties(tests/dn2cpp/lto_gc_root_test.cpp PROPERTIES COMPILE_OPTIONS "-O2;-flto=auto")
    set_source_files_properties(tests/dn2cpp/lto_gc_root_static.cpp PROPERTIES COMPILE_OPTIONS "-O2;-fno-lto")
    target_link_options(radical_lto_gc_root_test PRIVATE -flto=auto -O2)
    if(EXISTS "${RADICAL_TEST_DN2CPP_ROOT}/runtime/core/dn2cpp.h")
      if(WIN32)
        radical_add_test(invoke_valuetype
          SOURCES tests/dn2cpp/invoke_valuetype_test.cpp
          NO_DEFAULT_INCLUDES NO_DEFAULT_WARNINGS STANDALONE
          INCLUDES "${RADICAL_TEST_DN2CPP_ROOT}/runtime/core"
          DEFINES DN2CPP_USE_BOEHM_GC
          LIBS radical_test_dn2cpp_gc
          COMPILE_OPTIONS -O1)
      endif()
      radical_add_test(bridge_thread
        SOURCES tests/dn2cpp/bridge_thread_test.cpp
        NO_DEFAULT_INCLUDES NO_DEFAULT_WARNINGS STANDALONE
        INCLUDES "${RADICAL_TEST_DN2CPP_ROOT}/runtime/core"
        DEFINES DN2CPP_USE_BOEHM_GC
        LIBS radical_test_dn2cpp_gc Threads::Threads
        COMPILE_OPTIONS -O1)
      radical_add_test(dn2cpp_compact_metadata
        SOURCES tests/dn2cpp/compact_metadata_test.cpp
        NO_DEFAULT_INCLUDES NO_DEFAULT_WARNINGS STANDALONE
        INCLUDES "${RADICAL_TEST_DN2CPP_ROOT}/runtime/core"
        DEFINES DN2CPP_USE_BOEHM_GC
        LIBS radical_test_dn2cpp_gc Threads::Threads
        COMPILE_OPTIONS -O1)
    endif()
  endif()
  radical_add_test(texture_pack_manifest
    SOURCES tests/core/texture_pack_manifest_test.cpp runtime/render/texture_pack_manifest.cpp
            runtime/render/texture_pack_file.cpp runtime/core/sha256.cpp
    LIBS radical_xxhash)
  radical_add_test(texture_subst_manifest
    SOURCES tests/core/texture_subst_manifest_test.cpp runtime/render/texture_subst_manifest.cpp)
  # Radical's xxHash (namespaced) and a plain xxhash.c, as another library linked into the same program (a game's
  # GameAssembly.dll, a native plugin) builds one: every object of radical_xxhash is linked (--whole-archive), so a
  # symbol both define would fail the link.
  radical_add_test(xxhash_link
    SOURCES tests/core/xxhash_link_test.cpp ${xxhash_SOURCE_DIR}/xxhash.c
    INCLUDES ${xxhash_SOURCE_DIR}
    LIBS -Wl,--whole-archive radical_xxhash -Wl,--no-whole-archive
    STANDALONE)
  radical_add_test(texture_pack_preload
    SOURCES tests/core/texture_pack_preload_test.cpp runtime/render/texture_pack_preload.cpp
            runtime/render/texture_pack_file.cpp runtime/core/sha256.cpp
    LIBS radical_native_thread radical_lz4
    STANDALONE)
  radical_add_test(texture_budget SOURCES tests/core/texture_budget_test.cpp runtime/render/texture_budget.cpp)
  radical_add_test(exception_table SOURCES tests/scripting/exception_table_test.cpp)
  radical_add_test(exception_logging SOURCES tests/scripting/exception_logging_test.cpp RUNTIME BUILD_DIR)
  radical_add_test(unity_math SOURCES tests/core/unity_math_test.cpp runtime/core/unity_math.cpp)
  # Float sin, cos, atan2, pow ... that are the same bits on every platform: C99's special values, an ulp of the
  # libm's, and a digest of results that must be one constant everywhere.
  radical_add_test(det_math SOURCES tests/core/det_math_test.cpp)
  radical_add_test(frame_record
    SOURCES tests/core/frame_record_test.cpp runtime/player/frame_record.cpp
    LIBS radical_native_thread BUILD_DIR)
  radical_add_test(state_hash SOURCES tests/player/state_hash_test.cpp runtime/player/state_hash_core.cpp)
  radical_add_test(bench SOURCES tests/core/bench_test.cpp)
  radical_add_test(win32_shim_logic SOURCES tests/core/win32_shim_logic_test.cpp)
  radical_add_test(openssl_aes SOURCES tests/dn2cpp/openssl_aes_test.cpp runtime/dn2cpp/dn2cpp_openssl_aes.cpp)
  # The Vita shim itself, compiled on the host so its non-sceIo paths stay buildable.
  add_library(radical_win32_shim_host_check OBJECT runtime/dn2cpp/dn2cpp_win32_vita_shim.cpp)
  target_include_directories(radical_win32_shim_host_check PRIVATE runtime/dn2cpp)
  target_compile_options(radical_win32_shim_host_check PRIVATE -Wall -Wextra -Wno-unused-function)
  radical_add_test(win32_vita_shim
    SOURCES tests/dn2cpp/win32_vita_shim_test.cpp runtime/dn2cpp/dn2cpp_win32_vita_shim.cpp
    LIBS radical_native_thread STANDALONE)
  target_compile_definitions(radical_win32_vita_shim_test PRIVATE RADICAL_WIN32_SHIM_HOST_TEST)
  target_include_directories(radical_win32_vita_shim_test PRIVATE runtime/dn2cpp)
  target_compile_options(radical_win32_vita_shim_test PRIVATE -Wno-unused-function)
  radical_add_test(log SOURCES tests/core/log_test.cpp LIBS radical_log BUILD_DIR)
  radical_add_test(profile_frame
    SOURCES tests/core/profile_frame_test.cpp runtime/core/profile.cpp
    LIBS radical_log STANDALONE)
  radical_add_test(wake_signal SOURCES tests/core/wake_signal_test.cpp LIBS radical_native_thread)
  radical_add_test(cond_var SOURCES tests/core/cond_var_test.cpp LIBS radical_native_thread STANDALONE)
  radical_add_test(mutex SOURCES tests/core/mutex_test.cpp LIBS radical_native_thread)
  radical_add_test(ring_space SOURCES tests/core/ring_space_test.cpp runtime/render/ring_space.cpp)
  if(WIN32)
    radical_add_test(pc_unwind SOURCES tests/core/pc_unwind_test.cpp INCLUDES hosts STANDALONE)
    radical_add_test(object
      SOURCES tests/core/object_test.cpp runtime/core/object.cpp
              runtime/core/profile.cpp runtime/core/platform_win32.cpp runtime/core/language.cpp
      LIBS radical_log winmm STANDALONE)
    radical_add_test(object_cast
      SOURCES tests/core/object_cast_test.cpp runtime/core/object.cpp
              runtime/core/profile.cpp runtime/core/platform_win32.cpp runtime/core/language.cpp
      LIBS radical_log winmm)
  else()
    radical_add_test(object
      SOURCES tests/core/object_test.cpp runtime/core/object.cpp
              runtime/core/profile.cpp runtime/core/platform_posix.cpp runtime/core/language.cpp
      LIBS radical_log STANDALONE)
    radical_add_test(object_cast
      SOURCES tests/core/object_cast_test.cpp runtime/core/object.cpp
              runtime/core/profile.cpp runtime/core/platform_posix.cpp runtime/core/language.cpp
      LIBS radical_log)
  endif()
  radical_add_test(serialize_read_cache
    SOURCES tests/serialize/read_cache_test.cpp
    LIBS radical_serialize radical_tlsf
    INCLUDES hosts/vita)
  # The loader's descriptor pool (runtime/serialize/fd_pool.h, pooled_fs.h).
  radical_add_test(fd_pool
    SOURCES tests/serialize/fd_pool_test.cpp
    LIBS radical_serialize)
  radical_add_test(settings
    SOURCES tests/serialize/settings_test.cpp runtime/assets/settings.cpp
    LIBS radical_serialize STANDALONE)
  # Format-22 serialized files, LZ4 UnityFS bundles, TypeTree skipping/renaming and malformed bounds.
  radical_add_test(bundle_and_typetree
    SOURCES tests/serialize/bundle_and_typetree_test.cpp
    LIBS radical_serialize radical_lz4)
  # Multi-bundle AssetDatabase, stripped 0.0.0 version fallback, AssetBundle lookup, streamed scenes & icalls.
  radical_add_test(assetbundle
    SOURCES tests/serialize/assetbundle_test.cpp
    LIBS radical_lz4
    RUNTIME BUILD_DIR)
  radical_add_test(gxm_memory SOURCES tests/core/gxm_memory_test.cpp)
  radical_add_test(gxm_swizzle SOURCES tests/core/gxm_swizzle_test.cpp)
  radical_add_test(gxm_mips SOURCES tests/core/gxm_mips_test.cpp)
  radical_add_test(vita_shader_boot SOURCES tests/render/vita_shader_boot_test.cpp INCLUDES hosts/vita RUNTIME
    DEFINES RADICAL_BOOT_MASK="${CMAKE_SOURCE_DIR}/hosts/vita/shader_boot.png")
  radical_add_test(gxm_image SOURCES tests/core/gxm_image_test.cpp)
  radical_add_test(gxm_backbuffer_clear SOURCES tests/core/gxm_backbuffer_clear_test.cpp)
  radical_add_test(gxm_opaque_viewport SOURCES tests/core/gxm_opaque_viewport_test.cpp)
  radical_add_test(gxm_surface_keep SOURCES tests/core/gxm_surface_keep_test.cpp)
  radical_add_test(gxm_uniform_cache SOURCES tests/core/gxm_uniform_cache_test.cpp)
  radical_add_test(gxm_program_reflect SOURCES tests/core/gxm_program_reflect_test.cpp)
  radical_add_test(gxm_draw_cache SOURCES tests/core/gxm_draw_cache_test.cpp)
  radical_add_test(gxm_cross_uniform_tbdr_sort SOURCES tests/render/gxm_cross_uniform_tbdr_sort_test.cpp RUNTIME BUILD_DIR)
  radical_add_test(trophy
    SOURCES tests/core/trophy_test.cpp runtime/core/trophy_win32.cpp
    LIBS radical_log)
  radical_add_test(fsb5_audio
    SOURCES tests/audio/fsb5_audio_test.cpp
    LIBS radical_audio COMPILE_OPTIONS -Wno-unused-parameter)
  # mixer_test_common.cpp overrides global ::operator new/delete to check allocation counts.
  foreach(audio_suite core streamer priming)
    radical_add_test(audio_mixer_${audio_suite}
      SOURCES tests/audio/mixer_${audio_suite}_test.cpp tests/audio/mixer_test_common.cpp
      INCLUDES tests/audio
      LIBS radical_audio
      COMPILE_OPTIONS -Wno-unused-parameter
      STANDALONE)
  endforeach()
  # Streamer and priming are fast (<2s combined) and primarily synchronized via deterministic barriers,
  # but retain brief real-time scheduling / latency smoke checks that should not contend with parallel ctest load.
  set_tests_properties(audio_mixer_streamer audio_mixer_priming PROPERTIES RUN_SERIAL TRUE LABELS realtime)
  radical_add_test(cg_programs
    SOURCES tests/render/cg_programs_test.cpp runtime/render/program_source.cpp
            runtime/render/builtin_cg.cpp runtime/core/sha256.cpp
    LIBS radical_serialize BUILD_DIR)
  radical_add_test(gxp_cache
    SOURCES tests/render/gxp_cache_test.cpp runtime/gfx/gxm/shader_cache.cpp
            runtime/render/program_source.cpp runtime/render/builtin_cg.cpp
            runtime/core/sha256.cpp
    LIBS radical_serialize)
  # The Vita GPU time estimate (RADICAL_GPU_COST): GXP cost figures, scaling to the Vita, the per-frame record.
  radical_add_test(gpu_cost
    SOURCES tests/render/gpu_cost_test.cpp runtime/gfx/gpu_cost.cpp runtime/gfx/gxm/shader_cache.cpp
    LIBS radical_log BUILD_DIR)
  # Serialized string pooling (UTF-8/UTF-16 comparison, lazy scope, no standalone churn) and empty-array rules.
  radical_add_test(string_pool SOURCES tests/assets/string_pool_test.cpp RUNTIME)
  # Shader parameter layout: vector widths however Unity wrote them, plus lazy variant Cg-job export.
  radical_add_test(shader_params
    SOURCES tests/render/shader_params_test.cpp hosts/common/host_common.cpp
    INCLUDES hosts "${CMAKE_BINARY_DIR}/generated"
    LIBS radical_probes
    RUNTIME STANDALONE)
  # Unity 2020's direct managed arguments and return values for shader, material and blit calls.
  radical_add_test(shader_bindings SOURCES tests/render/shader_bindings_test.cpp RUNTIME BUILD_DIR)
  radical_add_test(mesh_bindings SOURCES tests/render/mesh_bindings_test.cpp RUNTIME BUILD_DIR)
  # Serialized demand-load Mesh lifecycle, packed IB bounds survival, rigid bone, CanvasRenderer/BakeMesh reload.
  radical_add_test(mesh_demand_load SOURCES tests/render/mesh_demand_load_test.cpp RUNTIME BUILD_DIR)
  # SkinnedMeshRenderer CPU skinning: any-bone rigid detection, pose cache + persistent VB, SIMD/scalar parity.
  radical_add_test(skinning SOURCES tests/render/skinning_test.cpp RUNTIME)
  # SpriteMask's stencil rules: which bit a mask range gets, which test a masked renderer gets.
  radical_add_test(sprite_atlas SOURCES tests/render/sprite_atlas_test.cpp RUNTIME BUILD_DIR)
  radical_add_test(sprite_mask SOURCES tests/render/sprite_mask_test.cpp RUNTIME)
  # Forward lighting: falloff, spherical harmonics, spot matrix, and pixel/vertex/SH light assignment.
  radical_add_test(lighting SOURCES tests/render/lighting_test.cpp RUNTIME)
  # UnityPerFrame ambient uniform binding (unlit + lit passes, glstate_lightmodel_ambient * 0.5, plan invalidation).
  radical_add_test(render_ambient_binding SOURCES tests/render/render_ambient_binding_test.cpp RUNTIME)
  if(WIN32)
    radical_add_test(legacy_prepass SOURCES tests/render/legacy_prepass_test.cpp RUNTIME BUILD_DIR GPU)
    set_tests_properties(legacy_prepass PROPERTIES SKIP_RETURN_CODE 77)
    radical_add_test(camera_depth_opaque SOURCES tests/render/camera_depth_opaque_test.cpp RUNTIME BUILD_DIR GPU)
    set_tests_properties(camera_depth_opaque PROPERTIES SKIP_RETURN_CODE 77)
    if(TEST camera_depth_opaque)
      add_test(NAME camera_depth_opaque_far_fallback
               COMMAND radical_runtime_tests --run camera_depth_opaque far-fallback
               WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
      set_tests_properties(camera_depth_opaque_far_fallback PROPERTIES SKIP_RETURN_CODE 77 LABELS "gpu")
    endif()
  endif()
  radical_add_test(lightmap SOURCES tests/render/lightmap_test.cpp RUNTIME BUILD_DIR)
  # Light grid cell clamping, 4-wide NEON chunking parity, GridTexture pool, and CullCache reuse in object_lights().
  radical_add_test(light_grid SOURCES tests/render/light_grid_test.cpp RUNTIME)
  # SpriteRenderer dynamic batching: texture/mask batch breaks and single-axis flip winding swap.
  radical_add_test(sprite_batch SOURCES tests/render/sprite_batch_test.cpp RUNTIME)
  # CachedDrawBinding under engine StencilOverride and provably safe zero-alpha SpriteRenderer culling.
  radical_add_test(masked_sprite_cache SOURCES tests/render/masked_sprite_cache_test.cpp RUNTIME)
  # Sprite::simplify_tight_mesh (RADICAL_SPRITE_RECT_MESH_OVER): exact quad collapse & safety rejections.
  radical_add_test(sprite_rect_mesh SOURCES tests/render/sprite_rect_mesh_test.cpp RUNTIME)
  # SpriteShapeRenderer static GPU geometry cache: Prepare upload, zero-write replay, tint reuse, invalidation.
  radical_add_test(sprite_shape_cache SOURCES tests/render/sprite_shape_cache_test.cpp RUNTIME)
  # Scene renderer sorting (opaque/transparent, sortingLayer, sortingOrder, sortingFudge, creation tie-breaker) and SpriteMask interaction.
  radical_add_test(scene_sort SOURCES tests/render/scene_sort_test.cpp RUNTIME BUILD_DIR GPU)
  # SortingGroup deserialization (Unity 2020 & Unity 6 schemas), icall/Behaviour parity, cloning, and grouped sort comparator.
  radical_add_test(sorting_group SOURCES tests/render/sorting_group_test.cpp RUNTIME BUILD_DIR)
  # Object lifetime rules of the player (wrappers of retired objects, scene unload reachability, activeSceneChanged),
  # against the whole engine with no managed runtime loaded.
  radical_add_test(scene_lifetime SOURCES tests/player/scene_lifetime_test.cpp RUNTIME BUILD_DIR)
  # Resources.UnloadUnusedAssets() and LoadSceneMode.Single automatic asset unloading, reload, and GC weak probing.
  radical_add_test(unload_unused_assets SOURCES tests/assets/unload_unused_assets_test.cpp RUNTIME BUILD_DIR)
  # Two-phase sequential scene loading (byte_start read order with deferred hierarchy/component wiring).
  radical_add_test(sequential_scene_load SOURCES tests/assets/sequential_scene_load_test.cpp RUNTIME BUILD_DIR)
  # Deferred MonoBehaviour ObjectRef fixups (sorted by target file + byte_start before OnAfterDeserialize) & GC pause scope.
  radical_add_test(scene_deferred_object_ref SOURCES tests/assets/deferred_object_ref_test.cpp RUNTIME BUILD_DIR)
  # Coroutines (WaitForSeconds/FixedUpdate/EndOfFrame, StopCoroutine) and Invoke scheduling/teardown.
  radical_add_test(coroutines SOURCES tests/player/coroutines_test.cpp RUNTIME BUILD_DIR)
  # Active-started tick dispatch lists (FixedUpdate/Update/LateUpdate): re-enable order, out-of-order sort, destroy prune, mid-dispatch mutation.
  radical_add_test(tick_dispatch SOURCES tests/player/tick_dispatch_test.cpp RUNTIME BUILD_DIR)
  # Camera.onPreCull/onPreRender/onPostRender static delegates (IL2CPP and dn2cpp), null short-circuit, caching, and mid-dispatch destruction.
  radical_add_test(camera_events SOURCES tests/player/camera_events_test.cpp RUNTIME BUILD_DIR)
  # Object.Instantiate, [RequireComponent] and graveyard deferral during nested callbacks.
  radical_add_test(instantiate SOURCES tests/player/instantiate_test.cpp RUNTIME BUILD_DIR)
  # LayerMask.NameToLayer / LayerToName and the obsolete GameObject.active.
  radical_add_test(layers_active SOURCES tests/core/layers_active_test.cpp RUNTIME BUILD_DIR)
  # BoxCollider (3D) as data: ClosestPoint under a transformed box, and its icalls.
  radical_add_test(box_collider SOURCES tests/core/box_collider_test.cpp RUNTIME BUILD_DIR)
  # PlayerPrefs.DeleteKey and PlayerPrefs.DeleteAll icalls and persistence.
  radical_add_test(prefs_delete SOURCES tests/core/prefs_delete_test.cpp RUNTIME BUILD_DIR)
  # PlayerPrefs escaping/persistence, AnimationCurve Hermite/WrapMode/BlittableArrayWrapper and MaterialPropertyBlock texture safety.
  radical_add_test(prefs_and_curve SOURCES tests/core/prefs_and_curve_test.cpp RUNTIME BUILD_DIR)
  # P0/P1/P2 Unity icalls: JsonUtility, Time.smoothDeltaTime, Gradient, ForceLoadFromInstanceID(EntityId&),
  # Input.anyKey/anyKeyDown, UnsafeUtility, Sprite.GetPhysicsShapeCount, Tilemap.GetUsedTilesNonAlloc,
  # Mesh.GetIndices/GetTriangles/GetLodCount, GameObject.isStatic, RenderTexture.depth.
  radical_add_test(icall_gaps SOURCES tests/core/icall_gaps_test.cpp RUNTIME BUILD_DIR)
  radical_add_test(u2020_core_bindings SOURCES tests/core/u2020_core_bindings_test.cpp RUNTIME BUILD_DIR)
  # Unity 6000.0 Class 2 parity wrappers and P1 2D/TK2D/Audio/TextMesh/SortingGroup icalls.
  radical_add_test(u6_2d_tk2d_audio_bindings SOURCES tests/core/u6_2d_tk2d_audio_bindings_test.cpp RUNTIME BUILD_DIR)
  # A PlayableDirector's PlayableGraph handle and root speed, against the whole engine with no managed runtime loaded.
  radical_add_test(director SOURCES tests/player/director_test.cpp RUNTIME BUILD_DIR)
  # Unity 6 & Unity 2020 Playables / Timeline / AudioTrack icall bindings and evaluation.
  radical_add_test(playables_bindings SOURCES tests/player/playables_bindings_test.cpp RUNTIME BUILD_DIR)
  add_test(NAME playables_bindings_u2020 COMMAND radical_runtime_tests --run playables_bindings u2020 WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  # Deterministic frame time (RADICAL_FIXED_DT): a constant unscaled step whatever timeScale is.
  radical_add_test(timing SOURCES tests/player/timing_test.cpp RUNTIME BUILD_DIR)
  # Memory stats reporting: dn2cpp_bridge breakdown and portable numeric block-count formatting.
  radical_add_test(stats_memory SOURCES tests/player/stats_memory_test.cpp RUNTIME BUILD_DIR)
  # Test-calls path canonicalization and sandbox boundary checks.
  radical_add_test(test_calls SOURCES tests/player/test_calls_test.cpp RUNTIME BUILD_DIR)
  # Real-time pacing for a hidden window: no vblank wait in the present, the loop holds the rate.
  radical_add_test(hidden_pacing SOURCES tests/player/hidden_pacing_test.cpp RUNTIME BUILD_DIR)
  # Fixed-display Screen.SetResolution clamping and desktop work-area fitting.
  radical_add_test(screen SOURCES tests/player/screen_test.cpp RUNTIME BUILD_DIR)
  # GameObject.SendMessage and MonoBehaviour.OnCancellationTokenCreated without a managed runtime.
  radical_add_test(send_message SOURCES tests/player/send_message_test.cpp RUNTIME BUILD_DIR)
  radical_add_test(ui_vertex_stream SOURCES tests/render/ui_vertex_stream_test.cpp RUNTIME)
  # GameObject.Find: active scene objects by name or path, from an index kept between calls; times it.
  radical_add_test(find SOURCES tests/player/find_test.cpp RUNTIME BUILD_DIR)
  radical_add_test(direct_bindings SOURCES tests/player/direct_bindings_test.cpp RUNTIME BUILD_DIR LABELS contract)
  radical_add_test(profile_script SOURCES tests/core/profile_script_test.cpp RUNTIME BUILD_DIR)
  # The PlayerLoop walk (the game's systems between Radical's phases) and RuntimeInitializeOnLoads.json's order.
  radical_add_test(player_loop SOURCES tests/player/player_loop_test.cpp RUNTIME BUILD_DIR)
  # Camera point conversions: world to viewport and screen, aspect, viewport rect and target texture.
  radical_add_test(camera_convert SOURCES tests/render/camera_convert_test.cpp RUNTIME BUILD_DIR)
  # RenderTexture.graphicsFormat of pooled targets and SystemInfo.graphicsUVStartsAtTop.
  radical_add_test(rt_format SOURCES tests/render/rt_format_test.cpp RUNTIME BUILD_DIR GPU)
  # Descriptor offsets and the GetTemporary return type are cached per managed runtime.
  radical_add_test(texture_bindings SOURCES tests/render/texture_bindings_test.cpp RUNTIME BUILD_DIR GPU STANDALONE)
  if(TARGET radical_texture_bindings_test)
    add_test(NAME texture_bindings_modern COMMAND radical_texture_bindings_test modern WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  endif()
  radical_add_test(rt_lifetime SOURCES tests/render/rt_lifetime_test.cpp RUNTIME BUILD_DIR GPU)
  # Camera.allowHDR and the half-float target an HDR camera with image effects draws into (hidden window).
  radical_add_test(camera_hdr SOURCES tests/render/camera_hdr_test.cpp RUNTIME BUILD_DIR GPU)
  radical_add_test(camera_stacking SOURCES tests/render/camera_stacking_test.cpp RUNTIME BUILD_DIR GPU)
  # Deferred identity Graphics.Blit(src, dst) elision and OnRenderImage chain handoff (hidden window).
  radical_add_test(blit_elision SOURCES tests/render/blit_elision_test.cpp RUNTIME BUILD_DIR GPU)
  # Shader variant selection: exact matches, and a multi_compile set's default keyword no material enables.
  radical_add_test(variant_select SOURCES tests/render/variant_select_test.cpp RUNTIME)
  # GrabPass's device side: the back buffer and a render target copied mid-frame (hidden window).
  radical_add_test(grab SOURCES tests/render/grab_test.cpp RUNTIME BUILD_DIR GPU)
  # D3D11 pipeline state keys (RasterKey, blend/depth keys) and draw_blend(ps, state.blend) parity.
  radical_add_test(d3d11_state SOURCES tests/render/d3d11_state_test.cpp RUNTIME BUILD_DIR)
  # A long run's driver memory stays bounded: DXVK's descriptor sets are recycled each frame (hidden window).
  radical_add_test(frame_end SOURCES tests/render/frame_end_test.cpp RUNTIME BUILD_DIR GPU)
  # OnRectTransformDimensionsChange: who gets it on a resize, an animated size, a reparent and a canvas scale change.
  radical_add_test(rect_dimensions SOURCES tests/render/rect_dimensions_test.cpp RUNTIME BUILD_DIR)
  # RectTransformUtility.PixelAdjustRect/Point edge cases and pixel-perfect CanvasRenderer transform-change dims.
  radical_add_test(pixel_adjust SOURCES tests/render/pixel_adjust_test.cpp RUNTIME BUILD_DIR)
  # Canvas.renderMode and worldCamera of a nested canvas are its root's.
  radical_add_test(canvas_nested SOURCES tests/render/canvas_nested_test.cpp RUNTIME BUILD_DIR)
  # Screen Space - Overlay canvas draw order: sortingOrder, then CanvasManager enable order.
  radical_add_test(canvas_overlay_order SOURCES tests/render/canvas_overlay_order_test.cpp RUNTIME BUILD_DIR)
  # Equal-depth Camera draw and query order: depth, then RenderManager enable order.
  radical_add_test(camera_enable_order SOURCES tests/render/camera_enable_order_test.cpp RUNTIME BUILD_DIR)
  # Camera & GraphicsSettings transparencySortMode/transparencySortAxis sorting across SceneCull and DrawMesh.
  radical_add_test(transparency_sort_mode SOURCES tests/render/transparency_sort_mode_test.cpp RUNTIME BUILD_DIR)
  # Canvas dirty-skip, SkippedRenderer classification, camera-move cache hits, and invalidation.
  radical_add_test(canvas_dirty_skip SOURCES tests/render/canvas_dirty_skip_test.cpp RUNTIME BUILD_DIR)
  # UI/Canvas CPU fast paths: RectTransform no-op setters, prepare_canvases pass skipping, MVP invariance, sparse xforms.
  radical_add_test(ui_canvas_fastpath SOURCES tests/render/ui_canvas_fastpath_test.cpp RUNTIME BUILD_DIR)
  # Camera lens icalls (clip planes, physical properties, lens shift) and the projection.
  radical_add_test(camera_lens SOURCES tests/render/camera_lens_test.cpp RUNTIME BUILD_DIR)
  # SystemInfo capability icalls, Camera.depthTextureMode, and scoped _CameraDepthTexture lifecycle.
  radical_add_test(system_info_depth SOURCES tests/render/system_info_depth_test.cpp RUNTIME BUILD_DIR)
  # AudioSource icalls: timeSamples, priority, and the 3D settings (bindings/audio.cpp).
  radical_add_test(audio_source_icalls SOURCES tests/audio/audio_source_icalls_test.cpp RUNTIME BUILD_DIR)
  add_test(NAME audio_source_icalls_priority_virtualization
           COMMAND radical_runtime_tests --run audio_source_icalls priority-virtualization
           WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  # AudioMixer: group volume chains, snapshots and transitions, exposed parameters, group pitch, Play On Awake.
  radical_add_test(audio_mixer SOURCES tests/audio/audio_mixer_test.cpp RUNTIME BUILD_DIR)
  # Who drives the mixer by default (RADICAL_AUDIO_CLOCK): a deterministic run's null mixer follows the frames.
  radical_add_test(audio_clock_default SOURCES tests/audio/audio_clock_default_test.cpp RUNTIME BUILD_DIR)
  add_test(NAME audio_clock_default_fixed_null
           COMMAND radical_runtime_tests --run audio_clock_default fixed-null
           WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  add_test(NAME audio_clock_default_fixed_realtime
           COMMAND radical_runtime_tests --run audio_clock_default fixed-realtime
           WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  add_test(NAME audio_clock_default_policy_overrides
           COMMAND radical_runtime_tests --run audio_clock_default policy-overrides
           WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  # CreateFsb5Clip() sync vs async policies (pre-start, post-start, startup-failure fallbacks), TRACE=1, and handle release.
  radical_add_test(fsb5_clip_policy SOURCES tests/audio/fsb5_clip_policy_test.cpp RUNTIME BUILD_DIR)
  add_test(NAME fsb5_clip_policy_frame_driven
           COMMAND radical_runtime_tests --run fsb5_clip_policy frame-driven
           WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  add_test(NAME fsb5_clip_policy_fail_loader
           COMMAND radical_runtime_tests --run fsb5_clip_policy fail-loader
           WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  add_test(NAME fsb5_clip_policy_fail_streamer
           COMMAND radical_runtime_tests --run fsb5_clip_policy fail-streamer
           WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  add_test(NAME fsb5_clip_policy_fail_output
           COMMAND radical_runtime_tests --run fsb5_clip_policy fail-output
           WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  # Async lazy AudioClip reads (RADICAL_AUDIO_PRELOAD=0 / preloadAudioData=false): real-time worker deferral, dedup,
  # cancellation/lifetime safety, opt-out, and deterministic/WAV synchronous fallback.
  radical_add_test(audio_async_lazy SOURCES tests/audio/audio_async_lazy_test.cpp RUNTIME BUILD_DIR)
  add_test(NAME audio_async_lazy_deterministic
           COMMAND radical_runtime_tests --run audio_async_lazy deterministic
           WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  add_test(NAME audio_async_lazy_wav
           COMMAND radical_runtime_tests --run audio_async_lazy wav
           WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  # Run the real mixer against simulated audout on the host. Give this test's device factory
  # its own name so it can link alongside the host's factory in radical_audio.
  radical_add_test(switch_audio
    SOURCES runtime/audio/tests/switch_audio_test.cpp runtime/audio/output_switch.cpp
    INCLUDES runtime/audio/tests LIBS radical_audio DEFINES make_device_output=make_switch_test_output
    COMPILE_OPTIONS -Wno-unused-parameter STANDALONE)

  radical_add_test(switch_input
    SOURCES runtime/input/tests/switch_input_test.cpp runtime/input/input_switch.cpp
            runtime/input/input.cpp runtime/input/script.cpp
    INCLUDES runtime/input/tests LIBS radical_log STANDALONE)
  add_test(NAME switch_input_hidden COMMAND radical_switch_input_test hidden)
  add_test(NAME switch_input_script COMMAND radical_switch_input_test script)

  # Legacy Input manager: axis smoothing/snap/deadzone, key transitions, input-script parsing and touch-to-mouse.
  radical_add_test(input SOURCES tests/input/input_test.cpp RUNTIME BUILD_DIR STANDALONE)
  # localToWorldMatrix counts every ancestor of a deep chain (render/renderer.h transform_local_to_world).
  radical_add_test(deep_transform SOURCES tests/render/deep_transform_test.cpp RUNTIME BUILD_DIR)
  # Transform.LookAt (bindings/core.cpp).
  radical_add_test(transform_look_at SOURCES tests/core/transform_look_at_test.cpp RUNTIME BUILD_DIR)
  # Hierarchical lazy world-space Transform cache: dirty propagation, parity, reparenting, non-uniform/negative scales.
  radical_add_test(transform_world_cache SOURCES tests/core/transform_world_cache_test.cpp RUNTIME BUILD_DIR)
  # Hot-path core icalls: GetComponentsForListInternal, Transform::Find, wrapper table chunks.
  radical_add_test(core_hotpath SOURCES tests/core/core_hotpath_test.cpp RUNTIME BUILD_DIR)
  # Burst shared memory, synchronous Unity Jobs (JobsUtility, JobHandle), and UnsafeUtility helpers.
  radical_add_test(jobs_burst SOURCES tests/core/jobs_burst_test.cpp RUNTIME BUILD_DIR)
  # LineRenderer's strip and icalls (render/line.h).
  radical_add_test(line_renderer SOURCES tests/render/line_test.cpp RUNTIME BUILD_DIR)
  # Mesh assets from a synthetic serialized mesh (render/mesh_decode.h).
  radical_add_test(mesh_decode SOURCES tests/render/mesh_decode_test.cpp RUNTIME BUILD_DIR)
  radical_add_test(ugui_sprite SOURCES tests/render/ugui_sprite_test.cpp RUNTIME BUILD_DIR)
  radical_add_test(tilemap SOURCES tests/render/tilemap_test.cpp RUNTIME BUILD_DIR)
radical_add_test(scene_prewarm SOURCES tests/render/scene_prewarm_test.cpp RUNTIME BUILD_DIR)
radical_add_test(first_use SOURCES tests/core/first_use_test.cpp RUNTIME BUILD_DIR)
radical_add_test(cdram_lru_eviction SOURCES tests/render/cdram_lru_eviction_test.cpp RUNTIME BUILD_DIR)
  radical_add_test(sprite_tiled SOURCES tests/render/sprite_tiled_test.cpp RUNTIME BUILD_DIR)
  radical_add_test(sprite_equiv_mvp_batch SOURCES tests/render/sprite_equiv_mvp_batch_test.cpp RUNTIME BUILD_DIR)
  radical_add_test(mesh_coalesce_opt SOURCES tests/render/mesh_coalesce_opt_test.cpp RUNTIME BUILD_DIR)
  radical_add_test(dynamic_batch_3d SOURCES tests/render/dynamic_batch_3d_test.cpp RUNTIME BUILD_DIR)
  add_test(NAME gpu_instancing COMMAND radical_runtime_tests --run dynamic_batch_3d instanced)
  add_test(NAME gpu_instancing_off COMMAND radical_runtime_tests --run dynamic_batch_3d off)
  radical_add_test(render_cache_state SOURCES tests/render/render_cache_state_test.cpp RUNTIME BUILD_DIR)
  radical_add_test(render_hotpath SOURCES tests/render/render_hotpath_test.cpp RUNTIME BUILD_DIR)
  radical_add_test(scene_cull SOURCES tests/render/scene_cull_test.cpp RUNTIME BUILD_DIR)
  radical_add_test(opaque_forward_add_batch SOURCES tests/render/opaque_forward_add_batch_test.cpp RUNTIME BUILD_DIR)
  radical_add_test(negative_scale_winding SOURCES tests/render/negative_scale_winding_test.cpp RUNTIME BUILD_DIR)
  radical_add_test(frame_blit_batch SOURCES tests/render/frame_blit_batch_test.cpp RUNTIME BUILD_DIR)
  # Texture substitution against the engine: binding to the data, own-texel checks, names, readable assets.
  radical_add_test(texture_subst SOURCES tests/render/texture_subst_test.cpp RUNTIME BUILD_DIR)
  # Lazy Texture2D pixel load from a scene file after load_scene() releases its object table (#289).
  radical_add_test(scene_embedded_texture SOURCES tests/serialize/scene_embedded_texture_test.cpp RUNTIME BUILD_DIR)
  # Streaming header/field reads for large objects (>64 KiB) and mip-by-mip Texture2D upload parity.
  radical_add_test(streaming_read SOURCES tests/serialize/streaming_read_test.cpp RUNTIME BUILD_DIR)
  if(WIN32)
    add_test(NAME cubemap COMMAND radical_runtime_tests --run streaming_read cubemap WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
    set_tests_properties(cubemap PROPERTIES SKIP_RETURN_CODE 77)
  endif()
  # The Animator's state machines, clip evaluation, events and root motion, headless (no managed runtime).
  radical_add_test(animator SOURCES tests/animation/animator_test.cpp RUNTIME BUILD_DIR)
  radical_add_test(parallel_animator SOURCES tests/animation/parallel_animator_test.cpp RUNTIME BUILD_DIR)
  set_tests_properties(parallel_animator PROPERTIES SKIP_RETURN_CODE 77)
  # Serialized demand-load of AnimationClip (Tier 1 header -> Tier 2a bindings -> Tier 2b curves) and GC reachability.
  radical_add_test(clip_demand_load SOURCES tests/animation/clip_demand_load_test.cpp RUNTIME BUILD_DIR)
  # Crunch decoder against untrusted input. MinGW ships no libasan/libubsan, so UBSan runs in trap mode and
  # _GLIBCXX_ASSERTIONS bounds-checks std::vector/std::array; any out-of-range access or bad shift aborts the test.
  radical_add_test(crunch_fuzz
    SOURCES tests/render/crunch_fuzz_test.cpp runtime/render/crunch.cpp
    DEFINES _GLIBCXX_ASSERTIONS
    COMPILE_OPTIONS -fsanitize=undefined -fsanitize-trap=undefined -fno-sanitize-recover=all
    STANDALONE)
  radical_add_test(bc_decode SOURCES tests/render/bc_decode_test.cpp runtime/render/bc_decode.cpp)
  radical_add_test(image_png SOURCES tests/render/image_png_test.cpp runtime/render/image.cpp BUILD_DIR)
  radical_add_test(texture_mips SOURCES tests/render/texture_mips_test.cpp RUNTIME)
  # SystemInfo.GetGraphicsFormat(DefaultFormat) for the project's colour space, gamma and linear.
  radical_add_test(default_format
    SOURCES tests/render/default_format_test.cpp runtime/render/formats.cpp runtime/render/crunch.cpp
    runtime/gfx/caps.cpp)
  # Physics2D: polygon decomposition alone, then the world against the whole engine with no managed runtime loaded.
  radical_add_test(physics2d_geometry SOURCES tests/physics2d/geometry_test.cpp runtime/physics2d/geometry.cpp)
  if(RADICAL_NAVMESH AND NOT VITA)
    radical_add_test(navmesh SOURCES tests/navigation/navmesh_test.cpp RUNTIME BUILD_DIR)
    radical_add_test(navmesh_agent SOURCES tests/navigation/agent_test.cpp RUNTIME BUILD_DIR)
  endif()
  if(RADICAL_PHYSICS3D)
    radical_add_test(physics3d SOURCES tests/physics3d/scene_test.cpp LIBS radical_physics3d STANDALONE)
    radical_add_test(physics3d_player SOURCES tests/physics3d/player_test.cpp RUNTIME BUILD_DIR)
    radical_add_test(physics3d_queries SOURCES tests/physics3d/queries_test.cpp RUNTIME BUILD_DIR)
    radical_add_test(physics3d_rigidbody SOURCES tests/physics3d/rigidbody_test.cpp RUNTIME BUILD_DIR)
    radical_add_test(physics3d_triggers SOURCES tests/physics3d/triggers_test.cpp RUNTIME BUILD_DIR)
    radical_add_test(physics3d_collisions SOURCES tests/physics3d/collisions_test.cpp RUNTIME BUILD_DIR)
  endif()
  radical_add_test(physics2d SOURCES tests/physics2d/physics2d_test.cpp RUNTIME BUILD_DIR)
  radical_add_test(physics2d_fast_dispatch SOURCES tests/physics2d/physics2d_fast_dispatch_test.cpp RUNTIME BUILD_DIR)
  radical_add_test(particles SOURCES tests/particles/particles_test.cpp RUNTIME BUILD_DIR)
  # Unity behaviour contracts that games' parity work depends on (each one broke silently once): the tracks of a
  # playing director, uGUI's hierarchy messages, unsupported paths logging once, and the invokers dn2cpp emits for
  # the methods Unity's native side calls. `ctest -L contract` runs just these.
  # byval_dispatch: the engine's by-value dispatch never picks a by-ref overload.
  # The test-only seams (tests/common/test_seams.h) are linked into radical_runtime_tests only, never into radical.
  radical_add_test(timeline_contract SOURCES tests/player/timeline_contract_test.cpp RUNTIME BUILD_DIR LABELS contract)
  # Legacy text (runtime/text): font files, glyph rasterization, TextGenerator layout, the font's glyph texture.
  radical_add_test(font_raster SOURCES tests/text/font_raster_test.cpp runtime/text/sfnt.cpp runtime/text/raster.cpp
    INCLUDES tests/text)
  radical_add_test(text_layout SOURCES tests/text/text_layout_test.cpp runtime/text/layout.cpp)
  radical_add_test(font_atlas SOURCES tests/text/font_atlas_test.cpp RUNTIME INCLUDES tests/text)
  radical_add_test(font_rects_and_refs SOURCES tests/text/font_rects_and_refs_test.cpp RUNTIME)
  radical_add_test(font_face_eviction SOURCES tests/text/font_face_eviction_test.cpp RUNTIME INCLUDES tests/text)
  radical_add_test(ugui_messages
    SOURCES tests/render/ugui_messages_test.cpp tests/common/test_seams.cpp RUNTIME BUILD_DIR LABELS contract)
  radical_add_test(log_once
    SOURCES tests/core/log_once_test.cpp tests/common/test_seams.cpp RUNTIME BUILD_DIR LABELS contract)
  radical_add_test(byval_dispatch SOURCES tests/scripting/byval_dispatch_test.cpp RUNTIME BUILD_DIR LABELS contract)
  find_program(RADICAL_TEST_PYTHON NAMES python3 python)
  if(RADICAL_TEST_PYTHON)
    add_test(NAME state_diff COMMAND ${RADICAL_TEST_PYTHON} -I ${CMAKE_SOURCE_DIR}/tests/player/state_diff_test.py ${CMAKE_SOURCE_DIR})
    add_test(NAME vita_timed_waits COMMAND ${RADICAL_TEST_PYTHON} -I ${CMAKE_SOURCE_DIR}/tests/core/vita_timed_waits_test.py ${CMAKE_SOURCE_DIR})
    add_test(NAME vita_sync_primitives COMMAND ${RADICAL_TEST_PYTHON} -I ${CMAKE_SOURCE_DIR}/tests/core/vita_sync_primitives_test.py ${CMAKE_SOURCE_DIR})
    add_test(NAME jobs_burst_parity COMMAND ${RADICAL_TEST_PYTHON} -I ${CMAKE_SOURCE_DIR}/tests/core/jobs_burst_parity_test.py ${CMAKE_SOURCE_DIR})
    if(WIN32)
      add_test(NAME host_refusal COMMAND ${RADICAL_TEST_PYTHON} -I ${CMAKE_SOURCE_DIR}/tests/tools/host_refusal_test.py
               $<TARGET_FILE:radical>)
      set_tests_properties(host_refusal PROPERTIES LABELS contract)
    endif()
    add_test(NAME audio_cli COMMAND ${RADICAL_TEST_PYTHON} -I ${CMAKE_SOURCE_DIR}/tests/audio/audio_cli_test.py
             $<TARGET_FILE:radical-audio>)
    add_test(NAME dump_cli COMMAND ${RADICAL_TEST_PYTHON} -I ${CMAKE_SOURCE_DIR}/tests/serialize/dump_cli_test.py
             $<TARGET_FILE:radical-dump>)
    add_executable(radical_shader_catalog_test tests/render/shader_catalog_test.cpp)
    target_compile_options(radical_shader_catalog_test PRIVATE -Wall -Wextra)
    target_include_directories(radical_shader_catalog_test PRIVATE tests/common)
    target_link_libraries(radical_shader_catalog_test PRIVATE radical_runtime radical_det_math)
    if(WIN32)
      target_link_options(radical_shader_catalog_test PRIVATE -static)
    endif()
    add_test(NAME shader_catalog COMMAND ${RADICAL_TEST_PYTHON} -I ${CMAKE_SOURCE_DIR}/tools/tests/test_shader_catalog.py
             $<TARGET_FILE:radical-dump> $<TARGET_FILE:radical_shader_catalog_test>)
    # The PC gate includes native tests and their Python drivers. Missing hardware is a failure here.
    if(RADICAL_ENGINE_GATE)
      if(NOT TEST gc_verify OR NOT TEST bridge_thread OR NOT TEST physics3d OR NOT TEST navmesh)
        message(FATAL_ERROR "Engine tests require Physics3D, NavMesh and dn2cpp (RADICAL_TEST_DN2CPP_ROOT)")
      endif()
      get_property(engine_tests DIRECTORY PROPERTY TESTS)
      set_property(TEST ${engine_tests} APPEND PROPERTY LABELS engine)
      set_property(TEST ${engine_tests} PROPERTY SKIP_RETURN_CODE)
    endif()
    add_test(NAME gate_tool COMMAND ${RADICAL_TEST_PYTHON} -I ${CMAKE_SOURCE_DIR}/tests/tools/gate_test.py ${CMAKE_SOURCE_DIR})
    add_test(NAME scene_cuts_tool COMMAND ${RADICAL_TEST_PYTHON} -I -B ${CMAKE_SOURCE_DIR}/tools/scene-cuts/tests/test_scene_cuts.py)
    # Transpiles a synthetic fixture with tools/dn2cpp-radical (trim on and off, with and without a preserve list) and
    # reads the method tables; skipped (77) without csc, the dn2cpp checkout or .NET 11.
    add_test(NAME native_invokers COMMAND ${RADICAL_TEST_PYTHON} -I ${CMAKE_SOURCE_DIR}/tests/dn2cpp/native_invokers_test.py
             --work ${CMAKE_BINARY_DIR}/native-invokers)
    set_tests_properties(native_invokers PROPERTIES SKIP_RETURN_CODE 77 LABELS contract)
    # Build and load a Windows GameAssembly.dll, then check GC barriers and .NET Framework interop.
    add_test(NAME dn2cpp_bridge COMMAND ${RADICAL_TEST_PYTHON} -I -B ${CMAKE_SOURCE_DIR}/tests/dn2cpp/test_dn2cpp_bridge.py
             --work ${CMAKE_BINARY_DIR}/dn2cpp-bridge)
    set_tests_properties(dn2cpp_bridge PROPERTIES SKIP_RETURN_CODE 77 LABELS contract TIMEOUT 3600 PROCESSORS 2)
    # dn2cpp's --float-semantics mono against values measured in Unity's Mono player; skipped (77) like native_invokers.
    add_test(NAME float_semantics COMMAND ${RADICAL_TEST_PYTHON} -I ${CMAKE_SOURCE_DIR}/tests/dn2cpp/float_semantics_test.py
             --work ${CMAKE_BINARY_DIR}/float-semantics)
    set_tests_properties(float_semantics PROPERTIES SKIP_RETURN_CODE 77 LABELS contract)
    # dn2cpp's dead-box elision for null-checked and popped value types; skipped (77) like native_invokers.
    add_test(NAME box_elision COMMAND ${RADICAL_TEST_PYTHON} -I ${CMAKE_SOURCE_DIR}/tests/dn2cpp/box_elision_test.py
             --work ${CMAKE_BINARY_DIR}/box-elision)
    set_tests_properties(box_elision PROPERTIES SKIP_RETURN_CODE 77 LABELS contract)
    # Single-precision UnityEngine.Mathf intrinsics under ieee32 and --float-semantics mono; skipped (77) like native_invokers.
    add_test(NAME mathf_intrinsics COMMAND ${RADICAL_TEST_PYTHON} -I ${CMAKE_SOURCE_DIR}/tests/dn2cpp/mathf_intrinsics_test.py
             --work ${CMAKE_BINARY_DIR}/mathf-intrinsics)
    set_tests_properties(mathf_intrinsics PROPERTIES SKIP_RETURN_CODE 77 LABELS contract)
    # dn2cpp runtime & codegen fast paths (inline interface/byref/casts, elem_addr_t, atomic alloc, entry-block cctor); skipped (77) like native_invokers.
    add_test(NAME fastpath_opt COMMAND ${RADICAL_TEST_PYTHON} -I ${CMAKE_SOURCE_DIR}/tests/dn2cpp/fastpath_opt_test.py
             --work ${CMAKE_BINARY_DIR}/fastpath-opt)
    set_tests_properties(fastpath_opt PROPERTIES SKIP_RETURN_CODE 77 LABELS contract)
    # The Unity conformance suite (docs/conformance.md): the probes in radical.exe against goldens recorded in Unity's
    # player; skipped (77) until the probes' player and its Radical build exist (tools/conformance/conformance.py).
    add_test(NAME unity_conformance COMMAND ${RADICAL_TEST_PYTHON} -I ${CMAKE_SOURCE_DIR}/tools/conformance/conformance.py
             test --radical-exe $<TARGET_FILE:radical>)
    set_tests_properties(unity_conformance PROPERTIES SKIP_RETURN_CODE 77 LABELS conformance TIMEOUT 1800)
    if(RADICAL_PHYSICS3D)
      get_directory_property(_radical_physx_src DIRECTORY runtime/physics3d DEFINITION physx_sdk_SOURCE_DIR)
      add_test(NAME physics3d_vita_neon COMMAND ${RADICAL_TEST_PYTHON} -I ${CMAKE_SOURCE_DIR}/tests/physics3d/vita_neon_test.py
               ${CMAKE_SOURCE_DIR} ${_radical_physx_src} ${CMAKE_COMMAND} ${CMAKE_CXX_COMPILER})
      add_test(NAME physics3d_conformance COMMAND ${RADICAL_TEST_PYTHON} -I ${CMAKE_SOURCE_DIR}/tools/conformance/conformance.py
               test physics3d-material physics3d-rotation-lock physics3d-trigger physics3d-sphere physics3d-collision
               physics3d-controller physics3d-controller-hierarchy physics3d-mesh
               physics3d-ccd physics3d-defaults physics3d-auto-sync physics3d-interpolation physics3d-interpolation-layer
               physics3d-joint-chain physics3d-joint-switch physics3d-joint-switch-filters physics3d-joint-axis
               physics3d-joint-scene-order physics3d-joint-scene-order-reverse
               physics3d-detection physics3d-removal physics3d-removal-gaps physics3d-ignore-collision
               physics3d-primitives physics3d-explosion physics3d-capsule-cast physics3d-collider-material
               --radical-exe $<TARGET_FILE:radical>)
      add_test(NAME physics3d_2020_conformance COMMAND ${RADICAL_TEST_PYTHON} -I ${CMAKE_SOURCE_DIR}/tools/conformance/conformance.py
               test joint-lifetime-forward joint-lifetime-reverse joint-lifetime-scene-forward joint-lifetime-scene-reverse
               --unity-2020 --radical-exe $<TARGET_FILE:radical>)
      set_tests_properties(physics3d_conformance physics3d_2020_conformance PROPERTIES SKIP_RETURN_CODE 77 LABELS conformance TIMEOUT 300)
    endif()
    if(RADICAL_NAVMESH AND NOT VITA)
      add_test(NAME navmesh_conformance COMMAND ${RADICAL_TEST_PYTHON} -I ${CMAKE_SOURCE_DIR}/tools/conformance/conformance.py
               test navmesh-steering navmesh-pause navmesh-arrival navmesh-boundary
               navmesh-boundary-refresh navmesh-boundary-refresh-small navmesh-boundary-refresh-large
               navmesh-carving navmesh-triangulation navmesh-raycast --radical-exe $<TARGET_FILE:radical>)
      add_test(NAME navmesh_2020_conformance COMMAND ${RADICAL_TEST_PYTHON} -I ${CMAKE_SOURCE_DIR}/tools/conformance/conformance.py
               test ramp-unassisted edge-projection --unity-2020 --radical-exe $<TARGET_FILE:radical>)
      set_tests_properties(navmesh_conformance navmesh_2020_conformance PROPERTIES SKIP_RETURN_CODE 77 LABELS conformance TIMEOUT 300)
    endif()
    # The suite's case files, probe docs, declared probes and goldens agree; needs nothing built.
    add_test(NAME conformance_cases COMMAND ${RADICAL_TEST_PYTHON} -I ${CMAKE_SOURCE_DIR}/tools/conformance/conformance.py
             check)
    add_test(NAME conformance_2020_cases COMMAND ${RADICAL_TEST_PYTHON} -I ${CMAKE_SOURCE_DIR}/tools/conformance/conformance.py
             check --unity-2020)
  endif()
  # No test or helper shows a window: every PC executable except the engine (radical) sets RADICAL_WINDOW=hidden
  # before main, overriding the caller's environment, and ctest passes it too. Compile once as an OBJECT library
  # (not STATIC, so the linker never drops its static constructor) and attach its object to every executable.
  add_library(radical_hidden_window OBJECT tests/common/hidden_window.cpp)
  target_compile_options(radical_hidden_window PRIVATE -Wall -Wextra)
  get_property(radical_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
  foreach(t IN LISTS radical_targets)
    if(NOT t STREQUAL "radical")
      get_target_property(t_type ${t} TYPE)
      if(t_type STREQUAL "EXECUTABLE")
        target_sources(${t} PRIVATE $<TARGET_OBJECTS:radical_hidden_window>)
      endif()
    endif()
  endforeach()
  get_property(radical_tests DIRECTORY PROPERTY TESTS)
  set_tests_properties(${radical_tests} PROPERTIES ENVIRONMENT "RADICAL_WINDOW=hidden")
  set_property(TEST gpu_instancing_off APPEND PROPERTY ENVIRONMENT "RADICAL_GPU_INSTANCING=0")
  # The notices of the libraries compiled in travel with the binary.
  configure_file(${CMAKE_SOURCE_DIR}/THIRD_PARTY_NOTICES ${CMAKE_BINARY_DIR}/THIRD_PARTY_NOTICES COPYONLY)

  # Best-effort Ninja build timings (docs/build.md).
  radical_build_setting(RADICAL_BUILD_TIMES times "${_radical_cache_home}/build-times.tsv" RADICAL_BUILD_TIMES_FILE)
  if(RADICAL_BUILD_TIMES_FILE MATCHES "^([Oo][Nn]|1|auto)$")
    set(RADICAL_BUILD_TIMES_FILE "${_radical_cache_home}/build-times.tsv")
  endif()
  if(NOT RADICAL_BUILD_TIMES_FILE STREQUAL "off" AND CMAKE_GENERATOR MATCHES "Ninja")
    include(tools/build_times.cmake)
  endif()
elseif(RADICAL_SWITCH)
  include(hosts/switch/switch.cmake)
elseif(VITA AND RADICAL_VITA_ENGINE_SDK)
  include(hosts/vita/engine_sdk.cmake)
elseif(VITA AND RADICAL_VITA_GAME)
  # A game on the Vita: its dn2cpp output, the dn2cpp runtime and Boehm (runtime/dn2cpp), and the engine, in one VPK.
  include(hosts/vita/game.cmake)
elseif(VITA)
  # The Vita host (vitasdk's toolchain file sets VITA): engine probes through the GXM backend.
  include(hosts/vita/vita.cmake)
endif()

# What this configure fetched goes into the fetch cache for the next checkout (radical_fetch_declare above).
radical_fetch_publish()

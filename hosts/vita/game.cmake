# radical_vita_game: a game's AOT C++ output (Radical's clean-room dn2cpp + upstream MIT bdwgc, runtime/dn2cpp) and
# Radical's engine, in one safe PS Vita VPK. dn2cpp is the Vita's only AOT backend: it needs DN2CPP_ROOT and no Unity
# sources.
# Included from the root CMakeLists.txt when RADICAL_VITA_GAME names a game package:
#   cpp/                         generated C++ (tools/dn2cpp-radical)
#   radical-game.txt             the host's configuration: title ID, name, data folder (hosts/vita/game_main.cpp)
#   cg/                          optional: the game's Cg programs (cg-programs.txt and its files, docs/vita-shaders.md),
#                                packed as app0:cg/
#   shader-cache/                optional: pre-compiled GXP blobs (RGXC entries, built ahead of time on Vita3K),
#                                packed as app0:shader-cache/

include("${VITASDK}/share/vita.cmake" REQUIRED)

# RADICAL_AOT_BACKEND names the backend for scripts that still pass it; dn2cpp is the only one.
set(RADICAL_AOT_BACKEND "dn2cpp" CACHE STRING "AOT runtime backend (dn2cpp only)")
set(RADICAL_VITA_HEAP_MB "0" CACHE STRING "optional soft C heap ceiling for speculative work, MiB (0 = automatic, reserve-driven)")
option(RADICAL_VITA_EXTENDED_MEMORY "ask for the extended user memory mode in the SFO (ATTRIBUTE2=12)" ON)
# TEST-ONLY controls in run.txt (the call harness, CDRAM ballast and cap; hosts/vita/game_main.cpp): OFF for every VPK a
# player gets, ON only through tools/recovered/build.py --vita-test-controls.
option(RADICAL_VITA_TEST_CONTROLS "honour run.txt's TEST-ONLY controls (test builds only)" OFF)

# Optional prebuilt libradical_game_code.a (compiled from this package's cpp/ with the same dn2cpp/ABI/toolchain
# inputs) so engine-only rebuilds skip re-compiling generated*.cpp and relink directly against the cached archive.
# Must be an absolute path accompanied by a matching <archive>.abi-stamp sidecar written when the archive was built.
set(RADICAL_VITA_PREBUILT_GAME_CODE "" CACHE STRING
  "optional absolute path to prebuilt libradical_game_code.a with matching .abi-stamp; skips compiling cpp/generated*.cpp")

if(NOT RADICAL_AOT_BACKEND STREQUAL "dn2cpp")
  message(FATAL_ERROR "RADICAL_AOT_BACKEND=${RADICAL_AOT_BACKEND}: the PS Vita builds with dn2cpp only "
                      "(the libil2cpp track is retired)")
endif()

set(_G ${RADICAL_VITA_GAME})
set(_REQ_FILES radical-game.txt)
if(NOT RADICAL_VITA_PREBUILT_GAME_CODE)
  list(APPEND _REQ_FILES cpp)
endif()
foreach(f IN LISTS _REQ_FILES)
  if(NOT EXISTS ${_G}/${f})
    message(FATAL_ERROR "RADICAL_VITA_GAME=${_G} has no ${f}")
  endif()
endforeach()

# The VPK's title ID and name, from radical-game.txt.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_G}/radical-game.txt")
file(STRINGS "${_G}/radical-game.txt" _title_id REGEX "^title_id " ENCODING UTF-8)
file(STRINGS "${_G}/radical-game.txt" _title REGEX "^title " ENCODING UTF-8)
file(STRINGS "${_G}/radical-game.txt" _short_title REGEX "^short_title " ENCODING UTF-8)
list(LENGTH _title _title_n)
if(_title_n GREATER 1 OR "${_title}" MATCHES ";")
  message(FATAL_ERROR "radical-game.txt: title may not contain ';' or appear more than once")
endif()
list(LENGTH _short_title _short_title_n)
if(_short_title_n GREATER 1 OR "${_short_title}" MATCHES ";")
  message(FATAL_ERROR "radical-game.txt: short_title may not contain ';' or appear more than once")
endif()
string(REGEX REPLACE "^title_id +" "" _title_id "${_title_id}")
string(REGEX REPLACE "^title +" "" _title "${_title}")
string(REGEX REPLACE "^short_title +" "" _short_title "${_short_title}")
if(NOT _title_id MATCHES "^[A-Z][A-Z][A-Z][A-Z][0-9][0-9][0-9][0-9][0-9]$")
  message(FATAL_ERROR "radical-game.txt: title_id '${_title_id}' is not four capital letters and five digits")
endif()
if(_title STREQUAL "")
  set(_title "${_title_id}")
endif()
string(LENGTH "${_title}" _title_bytes)
if(_title_bytes GREATER 51)
  message(FATAL_ERROR "radical-game.txt: title '${_title}' is ${_title_bytes} UTF-8 bytes; at most 51 fit in param.sfo STITLE")
endif()
if(NOT _short_title STREQUAL "")
  string(LENGTH "${_short_title}" _short_title_bytes)
  if(_short_title_bytes GREATER 51)
    message(FATAL_ERROR "radical-game.txt: short_title '${_short_title}' is ${_short_title_bytes} UTF-8 bytes; at most 51 fit in param.sfo STITLE")
  endif()
endif()

# Managed runtime, Boehm GC and platform layer. Their thread-creation wrap is the program's only one: every pthread
# gets SCE_KERNEL_THREAD_ATTR_VM and at least 256 KiB of stack. The engine's own threads (audio output, the mixer's
# streamer, the texture pack's loader) never run managed code and skip it (runtime/core/native_thread.h): ordinary
# attributes, 256 KiB of stack.
set(RADICAL_MIN_THREAD_STACK_KB 256)
# The GC's mode (tools/recovered/vita.py passes both, from the pack's vita.gc_time_slice_ms): Boehm's incremental mode
# with this time slice, its dirty bits from dn2cpp's write barriers (every reference store into the heap calls
# dn2cpp_gc_write_barrier), or OFF for collections that stop the world for their whole mark.
option(RADICAL_GC_INCREMENTAL "Boehm's incremental mode over dn2cpp's write barriers" ON)
set(RADICAL_GC_TIME_SLICE_MS "3" CACHE STRING "the incremental GC's time slice in ms")
if(NOT RADICAL_GC_TIME_SLICE_MS MATCHES "^[1-9][0-9]?$|^100$")
  message(FATAL_ERROR "RADICAL_GC_TIME_SLICE_MS=${RADICAL_GC_TIME_SLICE_MS}: a whole number of ms from 1 to 100")
endif()
if(RADICAL_GC_INCREMENTAL)
  set(_GC_INCREMENTAL 1)
else()
  set(_GC_INCREMENTAL 0)
endif()
set(RADICAL_DN2CPP_GC_MODE_DEFINES RADICAL_DN2CPP_GC_INCREMENTAL=${_GC_INCREMENTAL}
  RADICAL_DN2CPP_GC_TIME_SLICE_MS=${RADICAL_GC_TIME_SLICE_MS})

include(${CMAKE_SOURCE_DIR}/runtime/dn2cpp/dn2cpp_vita.cmake)
if(RADICAL_VITA_PREBUILT_GAME_CODE)
  if(NOT IS_ABSOLUTE "${RADICAL_VITA_PREBUILT_GAME_CODE}")
    message(FATAL_ERROR
      "RADICAL_VITA_PREBUILT_GAME_CODE must be an absolute path: ${RADICAL_VITA_PREBUILT_GAME_CODE}")
  endif()
  set(_PREBUILT_GAME_CODE "${RADICAL_VITA_PREBUILT_GAME_CODE}")
  if(NOT EXISTS "${_PREBUILT_GAME_CODE}" OR IS_DIRECTORY "${_PREBUILT_GAME_CODE}")
    message(FATAL_ERROR "RADICAL_VITA_PREBUILT_GAME_CODE does not name an existing archive: ${_PREBUILT_GAME_CODE}")
  endif()
  set(_PREBUILT_STAMP "${_PREBUILT_GAME_CODE}.abi-stamp")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_PREBUILT_GAME_CODE}" "${_PREBUILT_STAMP}")
  radical_dn2cpp_game_code_abi_fingerprint(_EXPECTED_GAME_CODE_ABI)
  if(NOT EXISTS "${_PREBUILT_STAMP}" OR IS_DIRECTORY "${_PREBUILT_STAMP}")
    message(FATAL_ERROR
      "RADICAL_VITA_PREBUILT_GAME_CODE requires sidecar ABI fingerprint stamp "
      "${_PREBUILT_STAMP} (expected abi_fingerprint_v1=${_EXPECTED_GAME_CODE_ABI}); refusing unverified archive")
  endif()
  file(READ "${_PREBUILT_STAMP}" _ACTUAL_STAMP_RAW)
  string(STRIP "${_ACTUAL_STAMP_RAW}" _ACTUAL_STAMP)
  if(NOT _ACTUAL_STAMP MATCHES "^abi_fingerprint_v1=([0-9a-f]+)$")
    message(FATAL_ERROR
      "RADICAL_VITA_PREBUILT_GAME_CODE sidecar stamp ${_PREBUILT_STAMP} is malformed: '${_ACTUAL_STAMP}' "
      "(expected abi_fingerprint_v1=${_EXPECTED_GAME_CODE_ABI})")
  endif()
  set(_ACTUAL_GAME_CODE_ABI "${CMAKE_MATCH_1}")
  if(NOT _ACTUAL_GAME_CODE_ABI STREQUAL _EXPECTED_GAME_CODE_ABI)
    message(FATAL_ERROR
      "RADICAL_VITA_PREBUILT_GAME_CODE ABI fingerprint mismatch for ${_PREBUILT_GAME_CODE}:\n"
      "  expected: ${_EXPECTED_GAME_CODE_ABI}\n"
      "  archive:  ${_ACTUAL_GAME_CODE_ABI} (from ${_PREBUILT_STAMP})\n"
      "Rebuild libradical_game_code.a against the current Radical/dn2cpp ABI headers, compiler, and flags.")
  endif()
  add_library(radical_game_code STATIC IMPORTED)
  set_target_properties(radical_game_code PROPERTIES IMPORTED_LOCATION "${_PREBUILT_GAME_CODE}")
  message(STATUS "Radical Vita game code: using prebuilt archive ${_PREBUILT_GAME_CODE} (ABI ${_EXPECTED_GAME_CODE_ABI})")
else()
  radical_dn2cpp_generated(radical_game_code ${_G}/cpp)
endif()
if(RADICAL_VITA_PREBUILT_ENGINE_SDK)
  option(RADICAL_NAVMESH "Read and query baked Unity NavMesh tiles with Detour" OFF)
  option(RADICAL_PHYSICS3D "Build the PhysX backend and enable 3D physics support" OFF)
  set(_SDK_DIR "${RADICAL_VITA_PREBUILT_ENGINE_SDK}")
  set(_SDK_MANIFEST "${_SDK_DIR}/sdk_manifest.cmake")
  if(NOT EXISTS "${_SDK_MANIFEST}")
    message(FATAL_ERROR
      "RADICAL_VITA_PREBUILT_ENGINE_SDK=${_SDK_DIR} has no sdk_manifest.cmake")
  endif()
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_SDK_MANIFEST}")
  include("${_SDK_MANIFEST}")
  if(NOT RADICAL_SDK_COMPILER_ID STREQUAL CMAKE_CXX_COMPILER_ID)
    message(FATAL_ERROR
      "RADICAL_VITA_PREBUILT_ENGINE_SDK compiler mismatch: SDK=${RADICAL_SDK_COMPILER_ID}, current=${CMAKE_CXX_COMPILER_ID}")
  endif()
  # Fail closed if the SDK's strict compatibility ABI fingerprint is missing or mismatches.
  radical_dn2cpp_game_code_compat_abi_fingerprint(_CURRENT_SDK_ABI_FP)
  if(NOT DEFINED RADICAL_SDK_ABI_FINGERPRINT OR "${RADICAL_SDK_ABI_FINGERPRINT}" STREQUAL "")
    message(FATAL_ERROR
      "RADICAL_VITA_PREBUILT_ENGINE_SDK=${_SDK_DIR} sdk_manifest.cmake is missing required "
      "RADICAL_SDK_ABI_FINGERPRINT; refusing unverified Engine SDK")
  endif()
  if(NOT RADICAL_SDK_ABI_FINGERPRINT STREQUAL _CURRENT_SDK_ABI_FP)
    message(FATAL_ERROR
      "RADICAL_VITA_PREBUILT_ENGINE_SDK ABI fingerprint mismatch for ${_SDK_DIR}:\n"
      "  SDK:     ${RADICAL_SDK_ABI_FINGERPRINT}\n"
      "  current: ${_CURRENT_SDK_ABI_FP}\n"
      "Rebuild the Engine SDK against the current Radical/dn2cpp/bdwgc ABI headers, compiler, and flags.")
  endif()
  # Validate GC and optional engine feature settings (fail closed on missing or mismatched values).
  if(RADICAL_GC_INCREMENTAL)
    set(_CUR_GC_INCREMENTAL_NORM "ON")
  else()
    set(_CUR_GC_INCREMENTAL_NORM "OFF")
  endif()
  if(RADICAL_PHYSICS3D)
    set(_CUR_PHYSICS3D_NORM "ON")
  else()
    set(_CUR_PHYSICS3D_NORM "OFF")
  endif()
  if(RADICAL_NAVMESH)
    set(_CUR_NAVMESH_NORM "ON")
  else()
    set(_CUR_NAVMESH_NORM "OFF")
  endif()
  if(NOT DEFINED RADICAL_SDK_GC_INCREMENTAL OR NOT RADICAL_SDK_GC_INCREMENTAL STREQUAL "${_CUR_GC_INCREMENTAL_NORM}")
    message(FATAL_ERROR
      "RADICAL_VITA_PREBUILT_ENGINE_SDK RADICAL_GC_INCREMENTAL mismatch for ${_SDK_DIR}: "
      "SDK=${RADICAL_SDK_GC_INCREMENTAL}, requested=${_CUR_GC_INCREMENTAL_NORM}")
  endif()
  if(NOT DEFINED RADICAL_SDK_GC_TIME_SLICE_MS OR NOT RADICAL_SDK_GC_TIME_SLICE_MS STREQUAL "${RADICAL_GC_TIME_SLICE_MS}")
    message(FATAL_ERROR
      "RADICAL_VITA_PREBUILT_ENGINE_SDK RADICAL_GC_TIME_SLICE_MS mismatch for ${_SDK_DIR}: "
      "SDK=${RADICAL_SDK_GC_TIME_SLICE_MS}, requested=${RADICAL_GC_TIME_SLICE_MS}")
  endif()
  if(NOT DEFINED RADICAL_SDK_PHYSICS3D OR NOT RADICAL_SDK_PHYSICS3D STREQUAL "${_CUR_PHYSICS3D_NORM}")
    message(FATAL_ERROR
      "RADICAL_VITA_PREBUILT_ENGINE_SDK RADICAL_PHYSICS3D mismatch for ${_SDK_DIR}: "
      "SDK=${RADICAL_SDK_PHYSICS3D}, requested=${_CUR_PHYSICS3D_NORM}")
  endif()
  if(NOT DEFINED RADICAL_SDK_NAVMESH OR NOT RADICAL_SDK_NAVMESH STREQUAL "${_CUR_NAVMESH_NORM}")
    message(FATAL_ERROR
      "RADICAL_VITA_PREBUILT_ENGINE_SDK RADICAL_NAVMESH mismatch for ${_SDK_DIR}: "
      "SDK=${RADICAL_SDK_NAVMESH}, requested=${_CUR_NAVMESH_NORM}")
  endif()
  set(_TLSF_LICENSE_SRC "${_SDK_DIR}/tlsf-license.txt")
  if(NOT EXISTS "${_TLSF_LICENSE_SRC}")
    message(FATAL_ERROR "RADICAL_VITA_PREBUILT_ENGINE_SDK is missing tlsf-license.txt")
  endif()
  if(NOT RADICAL_SDK_ARCHIVE_NAMES)
    message(FATAL_ERROR "RADICAL_VITA_PREBUILT_ENGINE_SDK=${_SDK_DIR} sdk_manifest.cmake has empty RADICAL_SDK_ARCHIVE_NAMES")
  endif()
  set(_SDK_EXTRA_ARCHIVES)
  foreach(_arch IN LISTS RADICAL_SDK_ARCHIVE_NAMES)
    if(NOT EXISTS "${_SDK_DIR}/${_arch}")
      message(FATAL_ERROR "RADICAL_VITA_PREBUILT_ENGINE_SDK=${_SDK_DIR} is missing staged archive ${_arch}")
    endif()
    if(_arch STREQUAL "libradical_runtime.a" OR _arch STREQUAL "libradical_vita_host.a"
       OR _arch STREQUAL "libdn2cpp_vita_runtime.a" OR _arch STREQUAL "libdn2cpp_vita_gc.a")
      continue()
    endif()
    list(APPEND _SDK_EXTRA_ARCHIVES "${_SDK_DIR}/${_arch}")
  endforeach()
  set(_AOT_LIBS
    radical_game_code
    "${_SDK_DIR}/libdn2cpp_vita_runtime.a"
    "${_SDK_DIR}/libdn2cpp_vita_gc.a"
  )
  set(_AOT_LINK_OPTIONS ${RADICAL_DN2CPP_LINK_OPTIONS} ${RADICAL_SDK_KERNEL_WRAPS})
  set(_AOT_SYSTEM_LIBS ${RADICAL_DN2CPP_SYSTEM_LIBS})
  # Use prebuilt libradical_vita_host.a when heap budget and test-control settings match;
  # otherwise compile only the 3 tiny host sources against the prebuilt engine archives.
  if(RADICAL_VITA_TEST_CONTROLS)
    set(_CUR_TEST_CONTROLS_NORM "ON")
  else()
    set(_CUR_TEST_CONTROLS_NORM "OFF")
  endif()
  set(_SDK_USE_PRELOWER FALSE)
  if(RADICAL_SDK_HEAP_MB STREQUAL "${RADICAL_VITA_HEAP_MB}" AND
     RADICAL_SDK_TEST_CONTROLS STREQUAL "${_CUR_TEST_CONTROLS_NORM}" AND
     EXISTS "${_SDK_DIR}/libradical_vita_host.a")
    # CMake requires at least one source file in add_executable; use an empty stub TU.
    set(_SDK_LINK_STUB "${CMAKE_CURRENT_BINARY_DIR}/sdk_link_stub.c")
    if(NOT EXISTS "${_SDK_LINK_STUB}")
      file(WRITE "${_SDK_LINK_STUB}" "/* Empty TU for prebuilt engine SDK link. */\n")
    endif()
    add_executable(radical_vita_game "${_SDK_LINK_STUB}")
    if(RADICAL_SDK_PRELOWERED_OBJECT AND EXISTS "${_SDK_DIR}/${RADICAL_SDK_PRELOWERED_OBJECT}")
      set(_SDK_USE_PRELOWER TRUE)
      set(_HOST_SDK_LIB)
      message(STATUS "Radical Vita engine SDK: linking pre-lowered native ARMv7 SDK ${_SDK_DIR}/${RADICAL_SDK_PRELOWERED_OBJECT} (non-LTO link)")
    else()
      set(_HOST_SDK_LIB -Wl,--whole-archive "${_SDK_DIR}/libradical_vita_host.a" -Wl,--no-whole-archive)
      message(STATUS "Radical Vita engine SDK: linking prebuilt SDK from ${_SDK_DIR} (zero engine/host C++ compiles)")
    endif()
  else()
    if(NOT RADICAL_SDK_TLSF_INCLUDE_DIR OR NOT EXISTS "${RADICAL_SDK_TLSF_INCLUDE_DIR}/tlsf.h")
      message(FATAL_ERROR
        "RADICAL_VITA_PREBUILT_ENGINE_SDK=${_SDK_DIR} is missing staged tlsf.h "
        "(RADICAL_SDK_TLSF_INCLUDE_DIR='${RADICAL_SDK_TLSF_INCLUDE_DIR}') required to rebuild Vita host TUs")
    endif()
    set(_SDK_HOST_TLSF_DEFS "${RADICAL_SDK_TLSF_DEFINES}")
    if(NOT _SDK_HOST_TLSF_DEFS)
      set(_SDK_HOST_TLSF_DEFS "TLSF_USED_SIZE_SUPPORT=1")
    endif()
    add_executable(radical_vita_game hosts/vita/game_main.cpp hosts/vita/il2cpp_static.cpp hosts/vita/heap.cpp)
    set(_boot_mask "${CMAKE_CURRENT_LIST_DIR}/shader_boot.png")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_boot_mask}")
    file(READ "${_boot_mask}" _mask HEX)
    string(REGEX REPLACE "(..)" "0x\\1," _mask "${_mask}")
    file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/shader_boot.inc" CONTENT "${_mask}")
    target_include_directories(radical_vita_game PRIVATE
      runtime "${CMAKE_CURRENT_BINARY_DIR}" "${RADICAL_SDK_TLSF_INCLUDE_DIR}")
    target_compile_definitions(radical_vita_game PRIVATE
      RADICAL_VITA_HEAP_MB=${RADICAL_VITA_HEAP_MB} ${_SDK_HOST_TLSF_DEFS})
    if(RADICAL_VITA_TEST_CONTROLS)
      target_compile_definitions(radical_vita_game PRIVATE RADICAL_VITA_TEST_CONTROLS=1)
    endif()
    if(RADICAL_PHYSICS3D)
      target_compile_definitions(radical_vita_game PRIVATE RADICAL_PHYSICS3D)
    endif()
    if(RADICAL_NAVMESH)
      target_compile_definitions(radical_vita_game PRIVATE RADICAL_NAVMESH)
    endif()
    target_compile_options(radical_vita_game PRIVATE -Wall -Wextra -Wno-unused-parameter)
    set(_HOST_SDK_LIB)
    message(STATUS "Radical Vita engine SDK: linking prebuilt SDK from ${_SDK_DIR} (rebuilding host TUs for heap=${RADICAL_VITA_HEAP_MB} MiB)")
  endif()
  target_link_options(radical_vita_game PRIVATE ${_AOT_LINK_OPTIONS} -Wl,--wrap=abort
    -Wl,--wrap=_ZSt20__throw_system_errori
    -Wl,-Map=${CMAKE_BINARY_DIR}/radical_vita_game.map)
  # Always keep host TUs and the empty link stub out of LTO (-fno-lto):
  # - When rebuilding host TUs, game_main.cpp defines --wrap=abort / __throw_system_error.
  # - When linking a pre-lowered native ARMv7 SDK object, sdk_link_stub.c must emit a native
  #   ARMv7 ELF object (never LLVM bitcode) so the link path stays 100% non-LTO.
  target_compile_options(radical_vita_game PRIVATE -fno-lto)
  if(RADICAL_VITA_LTO AND RADICAL_VITA_LTO_FLAG AND NOT _SDK_USE_PRELOWER)
    target_link_options(radical_vita_game PRIVATE ${RADICAL_VITA_LTO_FLAG})
  endif()
  if(_SDK_USE_PRELOWER)
    set(_ENGINE_SDK_LEADING "${_SDK_DIR}/${RADICAL_SDK_PRELOWERED_OBJECT}")
    set(_ENGINE_SDK_GROUP_LIBS ${_AOT_LIBS})
  else()
    set(_ENGINE_SDK_LEADING
      ${_HOST_SDK_LIB}
      -Wl,--whole-archive "${_SDK_DIR}/libradical_runtime.a" -Wl,--no-whole-archive
    )
    set(_ENGINE_SDK_GROUP_LIBS ${_SDK_EXTRA_ARCHIVES} ${_AOT_LIBS})
  endif()
  target_link_libraries(radical_vita_game PRIVATE
    ${_ENGINE_SDK_LEADING}
    -Wl,--start-group ${_ENGINE_SDK_GROUP_LIBS} -Wl,--end-group
    SceGxm_stub SceDisplay_stub SceCtrl_stub SceTouch_stub SceAudio_stub SceShaccCg_stub SceSysmodule_stub
    SceAppUtil_stub SceAppMgr_stub ScePower_stub SceCommonDialog_stub SceNpTrophy_stub_weak SceNpManager_stub_weak
    SceKernelDmacMgr_stub
    stdc++ m
    -Wl,--whole-archive pthread -Wl,--no-whole-archive
    ${_AOT_SYSTEM_LIBS}
  )
else()
  set(_TLSF_LICENSE_SRC "${tlsf_SOURCE_DIR}/tlsf.h")
  set(_AOT_LIBS radical_game_code dn2cpp_vita_runtime dn2cpp_vita_gc)
  set(_AOT_LINK_OPTIONS ${RADICAL_DN2CPP_LINK_OPTIONS})
  set(_AOT_SYSTEM_LIBS ${RADICAL_DN2CPP_SYSTEM_LIBS})
  add_executable(radical_vita_game hosts/vita/game_main.cpp hosts/vita/il2cpp_static.cpp hosts/vita/heap.cpp)
  # Embed the launch screen mask in the executable. No game resources or extra VPK entries are needed.
  set(_boot_mask "${CMAKE_CURRENT_LIST_DIR}/shader_boot.png")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_boot_mask}")
  file(READ "${_boot_mask}" _mask HEX)
  string(REGEX REPLACE "(..)" "0x\\1," _mask "${_mask}")
  file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/shader_boot.inc" CONTENT "${_mask}")
  target_include_directories(radical_vita_game PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
  target_compile_definitions(radical_vita_game PRIVATE RADICAL_VITA_HEAP_MB=${RADICAL_VITA_HEAP_MB})
  if(RADICAL_VITA_TEST_CONTROLS)
    target_compile_definitions(radical_vita_game PRIVATE RADICAL_VITA_TEST_CONTROLS=1)
  endif()
  target_compile_options(radical_vita_game PRIVATE -Wall -Wextra -Wno-unused-parameter)
  target_link_options(radical_vita_game PRIVATE ${_AOT_LINK_OPTIONS} -Wl,--wrap=abort
    -Wl,--wrap=_ZSt20__throw_system_errori
    -Wl,-Map=${CMAKE_BINARY_DIR}/radical_vita_game.map)
  if(RADICAL_VITA_LTO AND RADICAL_VITA_LTO_FLAG)
    # Keep game_main.cpp (--wrap=abort) out of LTO. CMake already passes CMAKE_CXX_FLAGS_<CONFIG>
    # to the link command, so engine LTO uses the build type's exact flags without mixing in
    # dn2cpp's -O2/-fwrapv/-fno-strict-aliasing flags.
    target_compile_options(radical_vita_game PRIVATE -fno-lto)
    target_link_options(radical_vita_game PRIVATE ${RADICAL_VITA_LTO_FLAG})
  endif()
  target_link_libraries(radical_vita_game PRIVATE
    radical_runtime radical_tlsf
    -Wl,--start-group ${_AOT_LIBS} -Wl,--end-group
    SceGxm_stub SceDisplay_stub SceCtrl_stub SceTouch_stub SceAudio_stub SceShaccCg_stub SceSysmodule_stub
    SceAppUtil_stub SceAppMgr_stub ScePower_stub SceCommonDialog_stub SceNpTrophy_stub_weak SceNpManager_stub_weak
    stdc++ m
    # The whole of pthread: libstdc++'s std::thread checks for its weak symbols at run time.
    -Wl,--whole-archive pthread -Wl,--no-whole-archive
    ${_AOT_SYSTEM_LIBS}
  )
endif()

# Safe, not UNSAFE: on a console the kernel refuses SCE_KERNEL_THREAD_ATTR_VM to an UNSAFE eboot (0x8002000E), and the
# GC stops threads with the ForVM calls, which need it (measured on the console, 2026-11-30). A safe eboot still loads
# ur0:data/libshacccg.suprx and reads and writes ux0:data and ux0:radical-data.
# RADICAL_VITA_PACK_RELOCS packs the relocation table between vita-elf-create and vita-make-fself
# (hosts/vita/relpack.cmake, docs/vita-game.md "Packed relocations"): a dn2cpp eboot has millions of pointers, and a
# console refuses a table of tens of MiB. OFF is vitasdk's vita_create_self as before.
option(RADICAL_VITA_PACK_RELOCS "pack the eboot's relocation table (tools/vita/relpack)" ON)
if(RADICAL_VITA_PACK_RELOCS)
  include(${CMAKE_CURRENT_LIST_DIR}/relpack.cmake)
  radical_vita_packed_self(eboot.bin radical_vita_game)
else()
  vita_create_self(eboot.bin radical_vita_game)
endif()
# Build param.sfo and the VPK directly with VERBATIM CMake lists instead of vita_create_vpk, because
# VitaSDK's vita_create_vpk uses legacy separate_arguments(VITA_MKSFOEX_FLAGS) which splits spaces and
# retains quotes in STITLE values.
set(_VITA_MKSFOEX "${VITA_MKSFOEX}")
if(_VITA_MKSFOEX STREQUAL "")
  set(_VITA_MKSFOEX "${VITASDK}/bin/vita-mksfoex")
endif()
set(_VITA_PACK_VPK "${VITA_PACK_VPK}")
if(_VITA_PACK_VPK STREQUAL "")
  set(_VITA_PACK_VPK "${VITASDK}/bin/vita-pack-vpk")
endif()

set(_SFO_ARGS)
if(RADICAL_VITA_EXTENDED_MEMORY)
  # More user main memory than the default 256 MiB (the 109 MiB expansion).
  list(APPEND _SFO_ARGS -d ATTRIBUTE2=12)
endif()
list(APPEND _SFO_ARGS -s "APP_VER=01.00" -s "TITLE_ID=${_title_id}")
if(NOT _short_title STREQUAL "")
  # Override only param.sfo STITLE (home-screen bubble label) while keeping "${_title}" for TITLE.
  list(APPEND _SFO_ARGS -s "STITLE=${_short_title}")
endif()

set(_EBOOT_PATH "${CMAKE_CURRENT_BINARY_DIR}/eboot.bin")
set(_SFO_OUT "${CMAKE_CURRENT_BINARY_DIR}/radical_vita_game.vpk_param.sfo")
set(_VPK_OUT "${CMAKE_CURRENT_BINARY_DIR}/radical_vita_game.vpk")
add_custom_command(
  OUTPUT "${_SFO_OUT}"
  COMMAND "${_VITA_MKSFOEX}" ${_SFO_ARGS} "${_title}" "${_SFO_OUT}"
  DEPENDS "${_EBOOT_PATH}"
  COMMENT "Generating param.sfo for radical_vita_game.vpk"
  VERBATIM
)

set(_VPK_PACK_ARGS -a "${_TLSF_LICENSE_SRC}=tlsf-license.txt" -a "${_G}/radical-game.txt=radical-game.txt")
set(_VPK_RESOURCES "${_TLSF_LICENSE_SRC}" "${_G}/radical-game.txt")

# Pack a minimal valid default LiveArea into every game VPK so PS Vita's ScePromoterUtil
# registers the title with LiveArea enabled on first install (tbl_appinfo[1363286379] without
# bit 0x1000). Without it, ScePromoterUtil marks the title as having no LiveArea and ignores
# pic0.png and sce_sys/livearea/ on all subsequent in-place upgrades until the bubble is deleted.
# Ports passing --vita-livearea replace all sce_sys/icon0.png, pic0.png, and livearea/* entries
# via tools/web-builder/livearea.py:pack_vpk_livearea().
set(_DEFAULT_LIVEAREA_DIR "${CMAKE_CURRENT_LIST_DIR}/default_livearea")
foreach(_la_pair IN ITEMS
    "icon0.png=sce_sys/icon0.png"
    "pic0.png=sce_sys/pic0.png"
    "bg0.png=sce_sys/livearea/contents/bg0.png"
    "startup.png=sce_sys/livearea/contents/startup.png"
    "template.xml=sce_sys/livearea/contents/template.xml")
  string(REPLACE "=" ";" _la_parts "${_la_pair}")
  list(GET _la_parts 0 _la_src_name)
  list(GET _la_parts 1 _la_dst_name)
  set(_la_src "${_DEFAULT_LIVEAREA_DIR}/${_la_src_name}")
  if(NOT EXISTS "${_la_src}")
    message(FATAL_ERROR "hosts/vita/default_livearea is missing required file ${_la_src_name}")
  endif()
  list(APPEND _VPK_PACK_ARGS -a "${_la_src}=${_la_dst_name}")
  list(APPEND _VPK_RESOURCES "${_la_src}")
endforeach()

# Every file: the package stage wrote only the manifest and what it names, and vita.py sends nothing else.
# Register the glob unconditionally (no if(EXISTS)) so creating cg/ after initial configure still triggers
# reconfigure via CONFIGURE_DEPENDS and packs its files into the VPK.
file(GLOB_RECURSE _CG_FILES CONFIGURE_DEPENDS RELATIVE "${_G}/cg" "${_G}/cg/*")
foreach(f IN LISTS _CG_FILES)
  list(APPEND _VPK_PACK_ARGS -a "${_G}/cg/${f}=cg/${f}")
  list(APPEND _VPK_RESOURCES "${_G}/cg/${f}")
endforeach()

if(EXISTS "${_G}/cg-jobs.bin")
  list(APPEND _VPK_PACK_ARGS -a "${_G}/cg-jobs.bin=cg-jobs.bin")
  list(APPEND _VPK_RESOURCES "${_G}/cg-jobs.bin")
endif()
if(EXISTS "${_G}/shader-cache.bin")
  list(APPEND _VPK_PACK_ARGS -a "${_G}/shader-cache.bin=shader-cache.bin")
  list(APPEND _VPK_RESOURCES "${_G}/shader-cache.bin")
endif()

# Register unconditionally so creating shader-cache/ after initial configure still triggers reconfigure.
file(GLOB_RECURSE _SHADER_CACHE_FILES CONFIGURE_DEPENDS RELATIVE "${_G}/shader-cache" "${_G}/shader-cache/*")
foreach(f IN LISTS _SHADER_CACHE_FILES)
  list(APPEND _VPK_PACK_ARGS -a "${_G}/shader-cache/${f}=shader-cache/${f}")
  list(APPEND _VPK_RESOURCES "${_G}/shader-cache/${f}")
endforeach()

add_custom_command(
  OUTPUT "${_VPK_OUT}"
  COMMAND "${_VITA_PACK_VPK}" ${_VPK_PACK_ARGS} -s "${_SFO_OUT}" -b "${_EBOOT_PATH}" "${_VPK_OUT}"
  DEPENDS "${_SFO_OUT}" "${_EBOOT_PATH}" ${_VPK_RESOURCES}
  COMMENT "Building vpk radical_vita_game.vpk"
  VERBATIM
)
add_custom_target(radical_vita_game.vpk-vpk ALL DEPENDS "${_VPK_OUT}")
if(TARGET eboot.bin-self)
  add_dependencies(radical_vita_game.vpk-vpk eboot.bin-self)
elseif(TARGET eboot.bin)
  add_dependencies(radical_vita_game.vpk-vpk eboot.bin)
endif()

# Prebuilt open-source Radical PS Vita Engine SDK (RADICAL_VITA_ENGINE_SDK=ON).
#
# Compiles Radical's engine libraries, dn2cpp runtime + Boehm GC, and Vita host objects once
# (requiring zero proprietary game code — only DN2CPP_ROOT) and stages all archives and link
# metadata into ${CMAKE_BINARY_DIR}/engine-sdk so any game's libradical_game_code.a can link
# against the prebuilt SDK via -DRADICAL_VITA_PREBUILT_ENGINE_SDK=<dir>.

include("${VITASDK}/share/vita.cmake" REQUIRED)

set(RADICAL_VITA_HEAP_MB "192" CACHE STRING "soft C heap budget for speculative work, MiB")
option(RADICAL_VITA_TEST_CONTROLS "honour run.txt's TEST-ONLY controls (test builds only)" OFF)
option(RADICAL_VITA_ENGINE_SDK_PRELOWER "pre-lower ThinLTO engine archives into a native ARMv7 relocatable .o for low-RAM non-LTO linking (e.g. WASM)" OFF)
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
set(RADICAL_MIN_THREAD_STACK_KB 256)

include(${CMAKE_SOURCE_DIR}/runtime/dn2cpp/dn2cpp_vita.cmake)

# Archive the radical_runtime OBJECT library so it can be distributed as libradical_runtime.a
# and linked with --whole-archive (preserving all static icall registration constructors).
add_library(radical_runtime_sdk_archive STATIC $<TARGET_OBJECTS:radical_runtime>)
set_target_properties(radical_runtime_sdk_archive PROPERTIES OUTPUT_NAME "radical_runtime")

# Vita game host objects (kept out of LTO because game_main.cpp defines --wrap=abort /
# --wrap=_ZSt20__throw_system_errori).
set(_boot_mask "${CMAKE_CURRENT_LIST_DIR}/shader_boot.png")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_boot_mask}")
file(READ "${_boot_mask}" _mask HEX)
string(REGEX REPLACE "(..)" "0x\\1," _mask "${_mask}")
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/shader_boot.inc" CONTENT "${_mask}")

add_library(radical_vita_host STATIC
  hosts/vita/game_main.cpp
  hosts/vita/il2cpp_static.cpp
  hosts/vita/heap.cpp
)
target_include_directories(radical_vita_host PRIVATE runtime "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(radical_vita_host PRIVATE radical_tlsf)
target_compile_definitions(radical_vita_host PRIVATE RADICAL_VITA_HEAP_MB=${RADICAL_VITA_HEAP_MB})
if(RADICAL_VITA_TEST_CONTROLS)
  target_compile_definitions(radical_vita_host PRIVATE RADICAL_VITA_TEST_CONTROLS=1)
endif()
target_compile_options(radical_vita_host PRIVATE -Wall -Wextra -Wno-unused-parameter)
if(RADICAL_VITA_LTO)
  target_compile_options(radical_vita_host PRIVATE -fno-lto)
endif()

set(_SDK_ARCHIVE_TARGETS
  radical_runtime_sdk_archive
  radical_vita_host
  radical_tlsf
  radical_det_math
  radical_log
  radical_native_thread
  radical_serialize
  radical_lz4
  radical_xxhash
  radical_audio
  radical_vorbis
  radical_box2d
  dn2cpp_vita_runtime
  dn2cpp_vita_gc
)
if(TARGET radical_navigation)
  list(APPEND _SDK_ARCHIVE_TARGETS radical_navigation)
endif()
if(TARGET radical_physics3d)
  list(APPEND _SDK_ARCHIVE_TARGETS radical_physics3d)
endif()

set(_SDK_DIR "${CMAKE_BINARY_DIR}/engine-sdk")
set(_SDK_STAMP "${_SDK_DIR}/sdk_manifest.cmake")
set(_SDK_COPY_CMDS)
set(_SDK_ARCHIVE_NAMES)
foreach(_tgt IN LISTS _SDK_ARCHIVE_TARGETS)
  list(APPEND _SDK_COPY_CMDS
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:${_tgt}>" "${_SDK_DIR}/$<TARGET_FILE_NAME:${_tgt}>"
  )
  get_target_property(_out_name ${_tgt} OUTPUT_NAME)
  if(NOT _out_name)
    set(_out_name "${_tgt}")
  endif()
  list(APPEND _SDK_ARCHIVE_NAMES "lib${_out_name}.a")
endforeach()

radical_dn2cpp_game_code_abi_fingerprint(_SDK_ABI_FP)
if(RADICAL_VITA_TEST_CONTROLS)
  set(_SDK_TEST_CONTROLS_NORM "ON")
else()
  set(_SDK_TEST_CONTROLS_NORM "OFF")
endif()
if(RADICAL_VITA_LTO)
  set(_SDK_LTO_NORM "ON")
else()
  set(_SDK_LTO_NORM "OFF")
endif()

set(_SDK_PRELOWER_OBJ "")
set(_SDK_PRELOWER_CMD)
if(RADICAL_VITA_ENGINE_SDK_PRELOWER)
  if(NOT RADICAL_VITA_IS_CLANG OR NOT RADICAL_VITA_LTO)
    message(FATAL_ERROR "RADICAL_VITA_ENGINE_SDK_PRELOWER=ON requires Clang + RADICAL_VITA_LTO=ON")
  endif()
  find_program(_LLD_EXECUTABLE NAMES ld.lld lld)
  if(NOT _LLD_EXECUTABLE)
    message(FATAL_ERROR "RADICAL_VITA_ENGINE_SDK_PRELOWER=ON requires ld.lld in PATH")
  endif()
  set(_SDK_PRELOWER_OBJ "radical_engine_prelowered.o")
  set(_SDK_PRELOWER_SUPPORT)
  foreach(_tgt IN LISTS _SDK_ARCHIVE_TARGETS)
    if(_tgt STREQUAL "radical_runtime_sdk_archive" OR _tgt STREQUAL "radical_vita_host"
       OR _tgt STREQUAL "dn2cpp_vita_runtime" OR _tgt STREQUAL "dn2cpp_vita_gc")
      continue()
    endif()
    list(APPEND _SDK_PRELOWER_SUPPORT "$<TARGET_FILE:${_tgt}>")
  endforeach()
  set(_SDK_PRELOWER_CMD
    COMMAND "${_LLD_EXECUTABLE}" -r -m armelf -mllvm -emulated-tls --lto-O2
      --whole-archive
      "$<TARGET_FILE:radical_runtime_sdk_archive>"
      "$<TARGET_FILE:radical_vita_host>"
      --no-whole-archive
      ${_SDK_PRELOWER_SUPPORT}
      -o "${_SDK_DIR}/${_SDK_PRELOWER_OBJ}"
  )
endif()

set(_SDK_MANIFEST_CONTENT
"# Auto-generated by Radical RADICAL_VITA_ENGINE_SDK build
set(RADICAL_SDK_COMPILER_ID \"${CMAKE_CXX_COMPILER_ID}\")
set(RADICAL_SDK_COMPILER_VERSION \"${CMAKE_CXX_COMPILER_VERSION}\")
set(RADICAL_SDK_BUILD_TYPE \"${CMAKE_BUILD_TYPE}\")
set(RADICAL_SDK_HEAP_MB \"${RADICAL_VITA_HEAP_MB}\")
set(RADICAL_SDK_TEST_CONTROLS \"${_SDK_TEST_CONTROLS_NORM}\")
set(RADICAL_SDK_VITA_LTO \"${_SDK_LTO_NORM}\")
set(RADICAL_SDK_VITA_LTO_FLAG \"${RADICAL_VITA_LTO_FLAG}\")
set(RADICAL_SDK_ABI_FINGERPRINT \"${_SDK_ABI_FP}\")
set(RADICAL_SDK_KERNEL_WRAPS \"${_RADICAL_KERNEL_OBJECT_WRAPS}\")
set(RADICAL_SDK_ARCHIVE_NAMES \"${_SDK_ARCHIVE_NAMES}\")
set(RADICAL_SDK_PRELOWERED_OBJECT \"${_SDK_PRELOWER_OBJ}\")
")
file(MAKE_DIRECTORY "${_SDK_DIR}")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/sdk_manifest.cmake.staging" "${_SDK_MANIFEST_CONTENT}")

add_custom_target(radical_vita_engine_sdk ALL
  COMMAND ${CMAKE_COMMAND} -E make_directory "${_SDK_DIR}"
  ${_SDK_COPY_CMDS}
  ${_SDK_PRELOWER_CMD}
  COMMAND ${CMAKE_COMMAND} -E copy_if_different "${tlsf_SOURCE_DIR}/tlsf.h" "${_SDK_DIR}/tlsf-license.txt"
  COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_BINARY_DIR}/sdk_manifest.cmake.staging" "${_SDK_STAMP}"
  DEPENDS ${_SDK_ARCHIVE_TARGETS}
  COMMENT "Staging prebuilt Radical Vita engine SDK in ${_SDK_DIR}"
  VERBATIM
)

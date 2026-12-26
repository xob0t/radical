# Clean-room MIT dn2cpp + upstream Boehm GC (8.2.8) built with vitasdk GCC against
# Radical's PS Vita PAL (dn2cpp_pal_vita.cpp) and Radical's Boehm platform layer for the Vita
# (gc/vita_platform.inc). Zero Unity libil2cpp sources are used. The PS Vita's only AOT backend.
#
# Needs:
#   DN2CPP_ROOT       dn2cpp checkout (runtime/core, third_party/bdwgc-upstream and third_party/zlib)
#   VITA_GC_DIR       optional: the GC platform layer's directory (default: gc/ beside this file:
#                     vita_platform.inc, shim/sys/mman.h, etc.)
#   RADICAL_DN2CPP_GC_MODE_DEFINES  optional: the GC's mode for the bridge (dn2cpp_radical.cpp: RADICAL_DN2CPP_GC_*)
#
# Defines:
#   dn2cpp_vita_gc, dn2cpp_vita_runtime     static libraries
#   RADICAL_DN2CPP_INCLUDES, _DEFINES, _FLAGS, _LINK_OPTIONS, _SYSTEM_LIBS
#   radical_dn2cpp_generated(<target> <dir>)

set(DN2CPP_ROOT "" CACHE PATH "dn2cpp repository root (runtime/core, third_party/bdwgc-upstream and third_party/zlib)")
set(VITA_GC_DIR "" CACHE PATH "Radical's PS Vita GC platform layer (default: runtime/dn2cpp/gc)")
set(RADICAL_DN2CPP_OPT "-O2" CACHE STRING "optimization flags for dn2cpp runtime and hot generated code")
set(RADICAL_DN2CPP_COLD_OPT "" CACHE STRING "optional optimization flags for cold generated TUs (generated_data_*, generated.cpp, generated_radmeta_*, generated_radinv_*)")
set(RADICAL_MIN_THREAD_STACK_KB "64" CACHE STRING "smallest thread stack allowed by sceKernelCreateThread wrap, in KiB")

if(NOT DN2CPP_ROOT)
  message(FATAL_ERROR "DN2CPP_ROOT is not set")
endif()
if(NOT VITA_GC_DIR)
  get_filename_component(_default_gc "${CMAKE_CURRENT_LIST_DIR}/gc" ABSOLUTE)
  set(VITA_GC_DIR "${_default_gc}")
endif()

set(_DN_CORE "${DN2CPP_ROOT}/runtime/core")
set(_DN_GC "${DN2CPP_ROOT}/third_party/bdwgc-upstream")
set(_DN_ZLIB "${DN2CPP_ROOT}/third_party/zlib")
set(_RAD_DN "${CMAKE_CURRENT_LIST_DIR}")

set(RADICAL_DN2CPP_DEFINES
  DN2CPP_USE_BOEHM_GC=1
  DN2CPP_NULL_CHECKS=1
  DN2CPP_ARITH_CHECKS=1
  GC_NOT_DLL=1
  GC_THREADS=1
  ALL_INTERIOR_POINTERS=1
  NO_EXECUTE_PERMISSION=1
  GC_NO_THREADS_DISCOVERY=1
  IGNORE_DYNAMIC_LOADING=1
  GC_DONT_REGISTER_MAIN_STATIC_DATA=1
  GC_BUILTIN_ATOMIC=1
  NDEBUG
)

set(RADICAL_DN2CPP_INCLUDES
  "${CMAKE_CURRENT_LIST_DIR}/.."
  "${_RAD_DN}"
  "${_DN_CORE}"
  "${_DN_GC}/include"
)

separate_arguments(_DN_OPT_LIST UNIX_COMMAND "${RADICAL_DN2CPP_OPT}")
set(RADICAL_DN2CPP_ABI_FLAGS
  -ffunction-sections -fdata-sections
  -fno-strict-aliasing -fwrapv -ffp-contract=off
  -fno-math-errno -fno-trapping-math -fexceptions
)
if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
  list(APPEND RADICAL_DN2CPP_ABI_FLAGS -fno-strict-overflow)
endif()
set(RADICAL_DN2CPP_COMMON_FLAGS
  ${_DN_OPT_LIST} ${RADICAL_DN2CPP_ABI_FLAGS}
)
set(RADICAL_DN2CPP_FLAGS ${RADICAL_DN2CPP_COMMON_FLAGS} -g)

if(NOT RADICAL_VITA_PREBUILT_ENGINE_SDK)
# ---- Upstream MIT bdwgc 8.2.8 + Radical's PS Vita stop-the-world & memblock arena ----
add_library(dn2cpp_vita_gc STATIC "${_RAD_DN}/dn2cpp_vita_gc.c")
target_include_directories(dn2cpp_vita_gc PRIVATE
  "${VITA_GC_DIR}" "${VITA_GC_DIR}/shim" "${_DN_GC}/include" "${_DN_GC}"
)
math(EXPR _MIN_STACK "${RADICAL_MIN_THREAD_STACK_KB} * 1024")
# MANUAL_VDB: incremental mode takes its dirty bits from dn2cpp's write barriers (GC_end_stubborn_change), as dn2cpp's
# own upstream build does; the Vita has no page protection to take them from.
target_compile_definitions(dn2cpp_vita_gc PRIVATE
  ${RADICAL_DN2CPP_DEFINES}
  MANUAL_VDB=1
  RADICAL_MIN_THREAD_STACK=${_MIN_STACK}
)
# bdwgc's single-TU amalgamation (extra/gc.c) benefits from -O3 inlining and loop unrolling
# on mark/reclaim/alloc hot paths (as recommended in extra/gc.c); placed after RADICAL_DN2CPP_FLAGS
# so it overrides the default -O2 while keeping -fno-strict-aliasing and -g intact.
target_compile_options(dn2cpp_vita_gc PRIVATE ${RADICAL_DN2CPP_FLAGS} -O3 -w)
if(RADICAL_VITA_LTO)
  # Boehm GC stack scanning and --wrap={sceKernelCreateThread,GC_register_my_thread} stay out of LTO.
  target_compile_options(dn2cpp_vita_gc PRIVATE -fno-lto)
endif()

# ---- dn2cpp C++17 core runtime + PS Vita PAL + Radical il2cpp_api.h C ABI bridge ----
file(GLOB _DN_CORE_SRCS "${_DN_CORE}/*.cpp")
file(GLOB _DN_INTRINSIC_SRCS "${_DN_CORE}/intrinsics/*.cpp")
list(FILTER _DN_INTRINSIC_SRCS EXCLUDE REGEX "/(dn2cpp_apple_crypto_digest|dn2cpp_openssl_crypto_digest|dn2cpp_http2_stream)\\.cpp$")
# Keep the CompressionNative_* shim and dn2cpp's bundled zlib in the static
# archive so the linker only pulls them into games that use compression.
file(GLOB _DN_ZLIB_SRCS "${_DN_ZLIB}/*.c")

add_library(dn2cpp_vita_runtime STATIC
  ${_DN_CORE_SRCS}
  ${_DN_INTRINSIC_SRCS}
  ${_DN_ZLIB_SRCS}
  "${_RAD_DN}/dn2cpp_pal_vita.cpp"
  "${_RAD_DN}/dn2cpp_win32_vita_shim.cpp"
  "${_RAD_DN}/dn2cpp_radical.cpp"
  "${_RAD_DN}/dn2cpp_nrbf.cpp"
)
target_include_directories(dn2cpp_vita_runtime PUBLIC ${RADICAL_DN2CPP_INCLUDES} PRIVATE "${_DN_ZLIB}")
target_compile_definitions(dn2cpp_vita_runtime PUBLIC ${RADICAL_DN2CPP_DEFINES})
target_compile_definitions(dn2cpp_vita_runtime PRIVATE ${RADICAL_DN2CPP_GC_MODE_DEFINES} DN2CPP_USE_ZLIB=1)
target_compile_options(dn2cpp_vita_runtime PRIVATE ${RADICAL_DN2CPP_FLAGS} -Wno-unused-variable -Wno-unused-but-set-variable -Wno-unused-function)
if(RADICAL_VITA_LTO)
  # Keep the dn2cpp runtime out of LTO so whole-program LTO analysis cannot drop stores to
  # write-only DN2CPP_GC_STATIC_ROOT globals that only Boehm GC scans via dn2cpp_roots, and so
  # dn2cpp's -O2/-fwrapv/-fno-strict-aliasing flags stay separate from the engine's LTO link.
  target_compile_options(dn2cpp_vita_runtime PRIVATE -fno-lto)
endif()
set_target_properties(dn2cpp_vita_runtime PROPERTIES CXX_STANDARD 17 CXX_EXTENSIONS ON)
endif()

# Effective compile options for generated game code (shared with the ABI fingerprint below).
set(RADICAL_DN2CPP_GAME_CODE_OPTIONS
  ${RADICAL_DN2CPP_COMMON_FLAGS} -g0
  -Wno-invalid-offsetof -Wno-unused-variable -Wno-unused-but-set-variable
)
if(RADICAL_VITA_LTO)
  # Keep generated game TUs out of LTO: managed statics placed in dn2cpp_roots are ordinary stores
  # scanned only via linker bounds by Boehm GC, which whole-program LTO can treat as write-only
  # and eliminate. This also preserves dn2cpp's exact FP/overflow/aliasing flags.
  list(APPEND RADICAL_DN2CPP_GAME_CODE_OPTIONS -fno-lto)
endif()

# Collects sorted "relpath=sha256" lines for every Radical/dn2cpp/bdwgc header that affects
# the managed-to-native binary ABI, registering each file in CMAKE_CONFIGURE_DEPENDS so
# incremental builds re-run configure and catch ABI changes.
function(_radical_dn2cpp_collect_abi_header_entries out_var)
  set(_abi_entries "")
  set(_il2cpp_hdr "${CMAKE_SOURCE_DIR}/runtime/scripting/il2cpp_api.h")
  if(EXISTS "${_il2cpp_hdr}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_il2cpp_hdr}")
    file(SHA256 "${_il2cpp_hdr}" _sha)
    list(APPEND _abi_entries "radical/runtime/scripting/il2cpp_api.h=${_sha}")
  endif()

  foreach(_tree_spec
      "radical/runtime/dn2cpp|${_RAD_DN}"
      "dn2cpp/runtime/core|${_DN_CORE}"
      "dn2cpp/bdwgc/include|${_DN_GC}/include")
    string(REPLACE "|" ";" _parts "${_tree_spec}")
    list(GET _parts 0 _prefix)
    list(GET _parts 1 _root)
    if(EXISTS "${_root}")
      file(GLOB_RECURSE _hdrs CONFIGURE_DEPENDS RELATIVE "${_root}"
        "${_root}/*.h" "${_root}/*.hpp" "${_root}/*.inc")
      list(SORT _hdrs)
      foreach(_rel IN LISTS _hdrs)
        set(_abs "${_root}/${_rel}")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_abs}")
        file(SHA256 "${_abs}" _sha)
        list(APPEND _abi_entries "${_prefix}/${_rel}=${_sha}")
      endforeach()
    endif()
  endforeach()

  list(SORT _abi_entries)
  set(${out_var} "${_abi_entries}" PARENT_SCOPE)
endfunction()

# Strips only explicitly non-ABI flags (optimization level, debug info, warnings/diagnostics,
# and include/sysroot/prefix paths) from a compiler flag string so any ABI-affecting flag or
# macro (-mfloat-abi=*, -mfpu=*, -mcpu=*, -fshort-enums, -D*, -U*, -std=*, etc.) is hashed.
function(_radical_dn2cpp_filter_compat_flags out_var raw_flags)
  set(_kept)
  separate_arguments(_tokens UNIX_COMMAND "${raw_flags}")
  set(_skip_next FALSE)
  foreach(_tok IN LISTS _tokens)
    if(_skip_next)
      set(_skip_next FALSE)
      continue()
    endif()
    if(_tok MATCHES "^(-I|-isystem|-iquote|-idirafter|-isysroot|--sysroot)$")
      set(_skip_next TRUE)
      continue()
    endif()
    if(_tok MATCHES "^(-I|-isystem|-iquote|-idirafter|-isysroot|--sysroot=|-ffile-prefix-map=|-fdebug-prefix-map=|-fmacro-prefix-map=)"
       OR _tok MATCHES "^-O([0-3szg]|fast)?$"
       OR _tok MATCHES "^-g([0-3]|gdb[0-3]?|dwarf(-[0-9])?|z(=.*)?|split-dwarf)?$"
       OR (_tok MATCHES "^-W" AND NOT _tok MATCHES "^-W[pal],")
       OR _tok MATCHES "^(-w$|-f(no-)?(color-diagnostics|diagnostics-)|-Qunused-arguments$|-pipe$)")
      continue()
    endif()
    list(APPEND _kept "${_tok}")
  endforeach()
  set(${out_var} "${_kept}" PARENT_SCOPE)
endfunction()

# Computes a strict binary-compatibility ABI fingerprint for matching a prebuilt Radical Vita
# Engine SDK against a game build. Hashes everything affecting binary ABI (system, processor,
# ISA/tune/FPU modes, compiler ID & major version, target triple, effective C/C++ global and
# per-configuration ABI flags & definitions, directory compile options/definitions, dn2cpp
# defines and non-opt ABI flags, any non-optimization flags injected via RADICAL_DN2CPP_OPT /
# RADICAL_DN2CPP_COLD_OPT, LTO mode, C++ standard, and all Radical/dn2cpp/bdwgc/il2cpp_api.h
# headers) while excluding only explicitly permitted optimization, debug/warning, and sysroot
# include path flags.
function(radical_dn2cpp_game_code_compat_abi_fingerprint out_var)
  string(TOUPPER "${CMAKE_BUILD_TYPE}" _bt_upper)
  get_directory_property(_dir_defs COMPILE_DEFINITIONS)
  get_directory_property(_dir_opts COMPILE_OPTIONS)
  if(RADICAL_VITA_LTO)
    set(_vita_lto_norm "1")
  else()
    set(_vita_lto_norm "0")
  endif()
  string(REGEX REPLACE "^([0-9]+).*$" "\\1" _compiler_major "${CMAKE_CXX_COMPILER_VERSION}")
  set(_c_all "${CMAKE_C_FLAGS}")
  set(_cxx_all "${CMAKE_CXX_FLAGS}")
  if(_bt_upper)
    string(APPEND _c_all " ${CMAKE_C_FLAGS_${_bt_upper}}")
    string(APPEND _cxx_all " ${CMAKE_CXX_FLAGS_${_bt_upper}}")
  endif()
  _radical_dn2cpp_filter_compat_flags(_abi_c_flags "${_c_all}")
  _radical_dn2cpp_filter_compat_flags(_abi_cxx_flags "${_cxx_all}")
  _radical_dn2cpp_filter_compat_flags(_abi_dn2cpp_opt "${RADICAL_DN2CPP_OPT}")
  _radical_dn2cpp_filter_compat_flags(_abi_dn2cpp_cold_opt "${RADICAL_DN2CPP_COLD_OPT}")
  set(_abi_dir_opts)
  foreach(_opt IN LISTS _dir_opts)
    _radical_dn2cpp_filter_compat_flags(_opt_kept "${_opt}")
    if(_opt_kept)
      list(APPEND _abi_dir_opts "${_opt_kept}")
    endif()
  endforeach()
  set(_fp "radical_vita_sdk_compat_abi_v3\n")
  string(APPEND _fp
    "system=${CMAKE_SYSTEM_NAME}\n"
    "processor=${CMAKE_SYSTEM_PROCESSOR}\n"
    "isa=${_VITA_ISA_MODE}\n"
    "tune=${_VITA_TUNE_MODE}\n"
    "fpu=${_VITA_FPU_MODE}\n"
    "compiler_id=${CMAKE_CXX_COMPILER_ID}\n"
    "compiler_major=${_compiler_major}\n"
    "compiler_target=${CMAKE_CXX_COMPILER_TARGET}\n"
    "abi_c_flags=${_abi_c_flags}\n"
    "abi_cxx_flags=${_abi_cxx_flags}\n"
    "abi_dn2cpp_opt=${_abi_dn2cpp_opt}\n"
    "abi_dn2cpp_cold_opt=${_abi_dn2cpp_cold_opt}\n"
    "abi_dir_opts=${_abi_dir_opts}\n"
    "dir_defs=${_dir_defs}\n"
    "dn2cpp_defines=${RADICAL_DN2CPP_DEFINES}\n"
    "dn2cpp_abi_flags=${RADICAL_DN2CPP_ABI_FLAGS}\n"
    "vita_lto=${_vita_lto_norm}\n"
    "vita_lto_flag=${RADICAL_VITA_LTO_FLAG}\n"
    "cxx_standard=17\n"
    "cxx_extensions=ON\n"
  )

  _radical_dn2cpp_collect_abi_header_entries(_abi_entries)
  foreach(_entry IN LISTS _abi_entries)
    string(APPEND _fp "${_entry}\n")
  endforeach()

  string(SHA256 _digest "${_fp}")
  set(${out_var} "${_digest}" PARENT_SCOPE)
endfunction()

# Computes a SHA-256 fingerprint of everything that affects the binary ABI of libradical_game_code.a:
# the Radical/dn2cpp/bdwgc headers that generated code includes, the compiler and target, and the
# effective compile defines and flags (including -fno-lto). Every hashed header is registered in
# CMAKE_CONFIGURE_DEPENDS so incremental builds re-run configure and catch ABI changes.
function(radical_dn2cpp_game_code_abi_fingerprint out_var)
  string(TOUPPER "${CMAKE_BUILD_TYPE}" _bt_upper)
  get_directory_property(_dir_defs COMPILE_DEFINITIONS)
  get_directory_property(_dir_opts COMPILE_OPTIONS)
  if(RADICAL_VITA_LTO)
    set(_vita_lto_norm "1")
  else()
    set(_vita_lto_norm "0")
  endif()
  set(_fp "radical_vita_game_code_abi_v1\n")
  string(APPEND _fp
    "system=${CMAKE_SYSTEM_NAME}\n"
    "processor=${CMAKE_SYSTEM_PROCESSOR}\n"
    "isa=${_VITA_ISA_MODE}\n"
    "compiler_id=${CMAKE_CXX_COMPILER_ID}\n"
    "compiler_ver=${CMAKE_CXX_COMPILER_VERSION}\n"
    "compiler_target=${CMAKE_CXX_COMPILER_TARGET}\n"
    "build_type=${CMAKE_BUILD_TYPE}\n"
    "cxx_flags=${CMAKE_CXX_FLAGS}\n"
    "cxx_flags_cfg=${CMAKE_CXX_FLAGS_${_bt_upper}}\n"
    "dir_defs=${_dir_defs}\n"
    "dir_opts=${_dir_opts}\n"
    "dn2cpp_defines=${RADICAL_DN2CPP_DEFINES}\n"
    "game_code_options=${RADICAL_DN2CPP_GAME_CODE_OPTIONS}\n"
    "game_code_cold_opt=${RADICAL_DN2CPP_COLD_OPT}\n"
    "vita_lto=${_vita_lto_norm}\n"
    "cxx_standard=17\n"
    "cxx_extensions=ON\n"
  )

  _radical_dn2cpp_collect_abi_header_entries(_abi_entries)
  foreach(_entry IN LISTS _abi_entries)
    string(APPEND _fp "${_entry}\n")
  endforeach()

  string(SHA256 _digest "${_fp}")
  set(${out_var} "${_digest}" PARENT_SCOPE)
endfunction()

function(radical_dn2cpp_generated target dir)
  file(GLOB _gen_srcs "${dir}/generated*.cpp")
  if(NOT _gen_srcs)
    message(FATAL_ERROR "no dn2cpp output (generated*.cpp) in ${dir}")
  endif()
  set(_hot_srcs)
  set(_cold_srcs)
  if(RADICAL_DN2CPP_COLD_OPT)
    foreach(_src IN LISTS _gen_srcs)
      get_filename_component(_base "${_src}" NAME)
      if(_base MATCHES "^(generated\\.cpp|generated_data_.*\\.cpp|generated_radmeta_.*\\.cpp|generated_radinv_.*\\.cpp|generated_platform_isa\\.cpp)$")
        list(APPEND _cold_srcs "${_src}")
      else()
        list(APPEND _hot_srcs "${_src}")
      endif()
    endforeach()
  else()
    set(_hot_srcs ${_gen_srcs})
  endif()

  # Under Clang, a PCH compiled with -O2 can be reused by -O1 TUs (both define __OPTIMIZE__=1
  # and neither defines __OPTIMIZE_SIZE__), but -Os/-Oz/-O0 change predefined macros and need
  # their own PCH on a companion OBJECT library so cold TUs still benefit from generated.h.pch.
  set(_split_cold_pch FALSE)
  if(_cold_srcs)
    separate_arguments(_cold_opt_list UNIX_COMMAND "${RADICAL_DN2CPP_COLD_OPT}")
    if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND
       (RADICAL_DN2CPP_COLD_OPT MATCHES "(^| )-O[s0z]( |$)" OR RADICAL_DN2CPP_OPT MATCHES "(^| )-O[s0z]( |$)"))
      set(_split_cold_pch TRUE)
    endif()
  endif()

  if(_split_cold_pch)
    set(_cold_target "${target}_cold")
    add_library(${_cold_target} OBJECT ${_cold_srcs})
    target_include_directories(${_cold_target} PRIVATE ${RADICAL_DN2CPP_INCLUDES} "${dir}")
    target_compile_definitions(${_cold_target} PRIVATE ${RADICAL_DN2CPP_DEFINES})
    target_compile_options(${_cold_target} PRIVATE ${RADICAL_DN2CPP_GAME_CODE_OPTIONS} ${_cold_opt_list})
    set_target_properties(${_cold_target} PROPERTIES CXX_STANDARD 17 CXX_EXTENSIONS ON)
    if(EXISTS "${dir}/generated.h")
      target_precompile_headers(${_cold_target} PRIVATE "${dir}/generated.h")
    endif()
    add_library(${target} STATIC ${_hot_srcs} $<TARGET_OBJECTS:${_cold_target}>)
  else()
    add_library(${target} STATIC ${_gen_srcs})
    if(_cold_srcs)
      set_source_files_properties(${_cold_srcs} PROPERTIES COMPILE_OPTIONS "${_cold_opt_list}")
    endif()
  endif()
  target_include_directories(${target} PRIVATE ${RADICAL_DN2CPP_INCLUDES} "${dir}")
  target_compile_definitions(${target} PRIVATE ${RADICAL_DN2CPP_DEFINES})
  # Generated C++ is compiled without DWARF (-g0): on full-sized games (500+ TUs / 60k+ types),
  # full DWARF inflates the ELF past 2 GiB and overflows vita-elf-create's ELF32 gelf_update_ehdr.
  # Function symbols in .symtab and DWARF for the engine and dn2cpp runtime remain intact.
  target_compile_options(${target} PRIVATE ${RADICAL_DN2CPP_GAME_CODE_OPTIONS})
  set_target_properties(${target} PROPERTIES CXX_STANDARD 17 CXX_EXTENSIONS ON)
  if(EXISTS "${dir}/generated.h")
    target_precompile_headers(${target} PRIVATE "${dir}/generated.h")
  endif()
  if(_cold_srcs)
    list(LENGTH _hot_srcs _n_hot)
    list(LENGTH _cold_srcs _n_cold)
    message(STATUS "dn2cpp tiered opt (${target}): ${_n_hot} hot TUs at '${RADICAL_DN2CPP_OPT}', ${_n_cold} cold TUs at '${RADICAL_DN2CPP_COLD_OPT}' (separate cold PCH=${_split_cold_pch})")
  endif()
  # Write a sidecar ABI fingerprint stamp beside the built archive so RADICAL_VITA_PREBUILT_GAME_CODE
  # can reject stale archives across ABI header, compiler, or flag changes.
  radical_dn2cpp_game_code_abi_fingerprint(_gc_abi_fp)
  set(_gc_stamp_content "abi_fingerprint_v1=${_gc_abi_fp}\n")
  set(_gc_expected_stamp "${CMAKE_CURRENT_BINARY_DIR}/${target}.abi-stamp.expected")
  set(_gc_expected_old "")
  if(EXISTS "${_gc_expected_stamp}")
    file(READ "${_gc_expected_stamp}" _gc_expected_old)
  endif()
  if(NOT _gc_expected_old STREQUAL _gc_stamp_content)
    file(WRITE "${_gc_expected_stamp}" "${_gc_stamp_content}")
  endif()
  set(_gc_live_stamp
    "${CMAKE_CURRENT_BINARY_DIR}/${CMAKE_STATIC_LIBRARY_PREFIX}${target}${CMAKE_STATIC_LIBRARY_SUFFIX}.abi-stamp")
  if(EXISTS "${_gc_live_stamp}")
    file(READ "${_gc_live_stamp}" _gc_live_old)
    if(NOT _gc_live_old STREQUAL _gc_stamp_content)
      file(REMOVE "${_gc_live_stamp}")
    endif()
  endif()
  add_custom_command(TARGET ${target} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      "${_gc_expected_stamp}" "$<TARGET_FILE:${target}>.abi-stamp"
    COMMENT "Writing ABI fingerprint stamp for ${target}"
  )
endfunction()

set(RADICAL_DN2CPP_LINK_OPTIONS
  -Wl,--defsym,__sce_headroom=0x10000 -Wl,--gc-sections
  -Wl,--wrap=sceKernelCreateThread -Wl,--wrap=GC_register_my_thread
)
set(RADICAL_DN2CPP_SYSTEM_LIBS
  SceLibKernel_stub SceKernelThreadMgr_stub SceSysmem_stub SceIofilemgr_stub SceRtc_stub
  SceAppMgr_stub SceProcessmgr_stub
)

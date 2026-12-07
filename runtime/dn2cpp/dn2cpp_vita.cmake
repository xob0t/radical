# Clean-room MIT dn2cpp + upstream Boehm GC (8.2.8) built with vitasdk GCC against
# Radical's PS Vita PAL (dn2cpp_pal_vita.cpp) and Radical's Boehm platform layer for the Vita
# (gc/vita_platform.inc). Zero Unity libil2cpp sources are used. The PS Vita's only AOT backend.
#
# Needs:
#   DN2CPP_ROOT       dn2cpp checkout (runtime/core and third_party/bdwgc-upstream)
#   VITA_GC_DIR       optional: the GC platform layer's directory (default: gc/ beside this file:
#                     vita_platform.inc, shim/sys/mman.h, etc.)
#   RADICAL_DN2CPP_GC_MODE_DEFINES  optional: the GC's mode for the bridge (dn2cpp_radical.cpp: RADICAL_DN2CPP_GC_*)
#
# Defines:
#   dn2cpp_vita_gc, dn2cpp_vita_runtime     static libraries
#   RADICAL_DN2CPP_INCLUDES, _DEFINES, _FLAGS, _LINK_OPTIONS, _SYSTEM_LIBS
#   radical_dn2cpp_generated(<target> <dir>)

set(DN2CPP_ROOT "" CACHE PATH "dn2cpp repository root (runtime/core and third_party/bdwgc-upstream)")
set(VITA_GC_DIR "" CACHE PATH "Radical's PS Vita GC platform layer (default: runtime/dn2cpp/gc)")
set(RADICAL_DN2CPP_OPT "-O2" CACHE STRING "optimization flags for dn2cpp runtime and generated code")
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
set(RADICAL_DN2CPP_COMMON_FLAGS
  ${_DN_OPT_LIST} -ffunction-sections -fdata-sections
  -fno-strict-aliasing -fno-strict-overflow -fwrapv -ffp-contract=off -fexceptions
)
set(RADICAL_DN2CPP_FLAGS ${RADICAL_DN2CPP_COMMON_FLAGS} -g)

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
target_compile_options(dn2cpp_vita_gc PRIVATE ${RADICAL_DN2CPP_FLAGS} -w)
if(RADICAL_VITA_LTO)
  # Boehm GC stack scanning and --wrap={sceKernelCreateThread,GC_register_my_thread} stay out of LTO.
  target_compile_options(dn2cpp_vita_gc PRIVATE -fno-lto)
endif()

# ---- dn2cpp C++17 core runtime + PS Vita PAL + Radical il2cpp_api.h C ABI bridge ----
file(GLOB _DN_CORE_SRCS "${_DN_CORE}/*.cpp")
file(GLOB _DN_INTRINSIC_SRCS "${_DN_CORE}/intrinsics/*.cpp")
list(FILTER _DN_INTRINSIC_SRCS EXCLUDE REGEX "/(dn2cpp_apple_crypto_digest|dn2cpp_openssl_crypto_digest|dn2cpp_http2_stream|dn2cpp_zlib_native)\\.cpp$")

add_library(dn2cpp_vita_runtime STATIC
  ${_DN_CORE_SRCS}
  ${_DN_INTRINSIC_SRCS}
  "${_RAD_DN}/dn2cpp_pal_vita.cpp"
  "${_RAD_DN}/dn2cpp_win32_vita_shim.cpp"
  "${_RAD_DN}/dn2cpp_radical.cpp"
  "${_RAD_DN}/dn2cpp_nrbf.cpp"
)
target_include_directories(dn2cpp_vita_runtime PUBLIC ${RADICAL_DN2CPP_INCLUDES})
target_compile_definitions(dn2cpp_vita_runtime PUBLIC ${RADICAL_DN2CPP_DEFINES})
target_compile_definitions(dn2cpp_vita_runtime PRIVATE ${RADICAL_DN2CPP_GC_MODE_DEFINES})
target_compile_options(dn2cpp_vita_runtime PRIVATE ${RADICAL_DN2CPP_FLAGS} -Wno-unused-variable -Wno-unused-but-set-variable -Wno-unused-function)
if(RADICAL_VITA_LTO)
  # Keep the dn2cpp runtime out of LTO so GCC whole-program ipa.cc analysis cannot drop stores to
  # write-only DN2CPP_GC_STATIC_ROOT globals that only Boehm GC scans via dn2cpp_roots, and so
  # dn2cpp's -O2/-fwrapv/-fno-strict-aliasing flags stay separate from the engine's LTO link.
  target_compile_options(dn2cpp_vita_runtime PRIVATE -fno-lto)
endif()
set_target_properties(dn2cpp_vita_runtime PROPERTIES CXX_STANDARD 17 CXX_EXTENSIONS ON)

function(radical_dn2cpp_generated target dir)
  file(GLOB _gen_srcs "${dir}/generated*.cpp")
  if(NOT _gen_srcs)
    message(FATAL_ERROR "no dn2cpp output (generated*.cpp) in ${dir}")
  endif()
  add_library(${target} STATIC ${_gen_srcs})
  target_include_directories(${target} PRIVATE ${RADICAL_DN2CPP_INCLUDES} "${dir}")
  target_compile_definitions(${target} PRIVATE ${RADICAL_DN2CPP_DEFINES})
  # Generated C++ is compiled without DWARF (-g0): on full-sized games (500+ TUs / 60k+ types),
  # full DWARF inflates the ELF past 2 GiB and overflows vita-elf-create's ELF32 gelf_update_ehdr.
  # Function symbols in .symtab and DWARF for the engine and dn2cpp runtime remain intact.
  target_compile_options(${target} PRIVATE ${RADICAL_DN2CPP_COMMON_FLAGS} -g0
    -Wno-invalid-offsetof -Wno-unused-variable -Wno-unused-but-set-variable)
  if(RADICAL_VITA_LTO)
    # Keep generated game TUs out of LTO: managed statics placed in dn2cpp_roots are ordinary stores
    # scanned only via linker bounds by Boehm GC, which whole-program LTO can treat as write-only
    # and eliminate. This also preserves dn2cpp's exact FP/overflow/aliasing flags.
    target_compile_options(${target} PRIVATE -fno-lto)
  endif()
  set_target_properties(${target} PROPERTIES CXX_STANDARD 17 CXX_EXTENSIONS ON)
  if(EXISTS "${dir}/generated.h")
    target_precompile_headers(${target} PRIVATE "${dir}/generated.h")
  endif()
endfunction()

set(RADICAL_DN2CPP_LINK_OPTIONS
  -Wl,--defsym,__sce_headroom=0x10000 -Wl,--gc-sections
  -Wl,--wrap=sceKernelCreateThread -Wl,--wrap=GC_register_my_thread
)
set(RADICAL_DN2CPP_SYSTEM_LIBS
  SceLibKernel_stub SceKernelThreadMgr_stub SceSysmem_stub SceIofilemgr_stub SceRtc_stub
  SceAppMgr_stub SceProcessmgr_stub
)

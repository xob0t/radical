# Static AArch64 runtime for the libnx host. DN2CPP_ROOT points to the
# dn2cpp checkout with the same Radical patch used for source generation.
set(DN2CPP_ROOT "" CACHE PATH "Patched dn2cpp source tree")
set(RADICAL_DN2CPP_OPT "-O2" CACHE STRING "Optimization options for dn2cpp runtime and generated code")
if(NOT EXISTS "${DN2CPP_ROOT}/runtime/core/dn2cpp.h")
  message(FATAL_ERROR "DN2CPP_ROOT must point to a patched dn2cpp source tree")
endif()

set(_dn "${CMAKE_CURRENT_LIST_DIR}")
set(_core "${DN2CPP_ROOT}/runtime/core")
set(_gc "${DN2CPP_ROOT}/third_party/bdwgc-upstream")
set(_zlib "${DN2CPP_ROOT}/third_party/zlib")
set(RADICAL_DN2CPP_INCLUDES "${_dn}/.." "${_dn}" "${_core}" "${_gc}/include" "${_dn}/switch")
set(RADICAL_DN2CPP_DEFINES
  DN2CPP_USE_BOEHM_GC=1 DN2CPP_NULL_CHECKS=1 DN2CPP_ARITH_CHECKS=1
  GC_NOT_DLL=1 GC_THREADS=1 ALL_INTERIOR_POINTERS=1 NO_EXECUTE_PERMISSION=1
  IGNORE_DYNAMIC_LOADING=1 GC_BUILTIN_ATOMIC=1 NDEBUG)
separate_arguments(_opt UNIX_COMMAND "${RADICAL_DN2CPP_OPT}")
set(RADICAL_DN2CPP_FLAGS ${_opt} -fno-lto -fno-strict-aliasing -fno-strict-overflow
  -fwrapv -ffp-contract=off -fno-math-errno -fno-trapping-math -fexceptions)

add_library(dn2cpp_switch_gc STATIC "${_dn}/dn2cpp_switch_gc.c")
target_include_directories(dn2cpp_switch_gc PRIVATE "${_dn}/gc/shim" "${_gc}" "${_gc}/include" "${_dn}/switch")
target_compile_definitions(dn2cpp_switch_gc PRIVATE ${RADICAL_DN2CPP_DEFINES} MANUAL_VDB=1)
target_compile_options(dn2cpp_switch_gc PRIVATE ${RADICAL_DN2CPP_FLAGS} -O3)

# The console PAL and Windows CoreLib compatibility layer share their
# newlib fallbacks. The sceKernel and sceIo fast paths stay Vita-only.
file(GLOB _runtime "${_core}/*.cpp" "${_core}/intrinsics/*.cpp" "${_zlib}/*.c")
list(FILTER _runtime EXCLUDE REGEX "/(dn2cpp_apple_crypto_digest|dn2cpp_openssl_crypto_digest|dn2cpp_http2_stream)\\.cpp$")
add_library(dn2cpp_switch_runtime STATIC ${_runtime}
  "${_dn}/dn2cpp_pal_vita.cpp" "${_dn}/dn2cpp_win32_vita_shim.cpp"
  "${_dn}/dn2cpp_radical.cpp" "${_dn}/dn2cpp_nrbf.cpp")
target_include_directories(dn2cpp_switch_runtime PUBLIC ${RADICAL_DN2CPP_INCLUDES} PRIVATE "${_zlib}")
target_compile_definitions(dn2cpp_switch_runtime PUBLIC ${RADICAL_DN2CPP_DEFINES}
  PRIVATE ${RADICAL_DN2CPP_GC_MODE_DEFINES} DN2CPP_USE_ZLIB=1)
target_compile_options(dn2cpp_switch_runtime PRIVATE ${RADICAL_DN2CPP_FLAGS})
set_target_properties(dn2cpp_switch_runtime PROPERTIES CXX_STANDARD 17 CXX_EXTENSIONS ON)
target_link_libraries(dn2cpp_switch_runtime PUBLIC dn2cpp_switch_gc)

function(radical_dn2cpp_generated target dir)
  file(GLOB _generated CONFIGURE_DEPENDS "${dir}/*.cpp")
  if(NOT _generated)
    message(FATAL_ERROR "No dn2cpp output (generated*.cpp) in ${dir}")
  endif()
  add_library(${target} STATIC ${_generated})
  target_include_directories(${target} PRIVATE "${dir}")
  target_link_libraries(${target} PUBLIC dn2cpp_switch_runtime)
  target_compile_options(${target} PRIVATE ${RADICAL_DN2CPP_FLAGS} -g0 -Wno-invalid-offsetof)
  set_target_properties(${target} PROPERTIES CXX_STANDARD 17 CXX_EXTENSIONS ON)
  if(EXISTS "${dir}/generated.h")
    target_precompile_headers(${target} PRIVATE "${dir}/generated.h")
  endif()
endfunction()

# The VM thread probe (vmprobe.c). build.sh builds it on green, in vitasdk/vitasdk; run.sh runs it on a console.
cmake_minimum_required(VERSION 3.20)
set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "")
project(vmprobe C ASM)
include("$ENV{VITASDK}/share/vita.cmake" REQUIRED)

set(LIBS SceLibKernel_stub SceKernelThreadMgr_stub SceKernelModulemgr_stub SceIofilemgr_stub SceSysmem_stub)

function(probe name title safe)
  add_executable(${name} vmprobe.c regs.S)
  target_compile_definitions(${name} PRIVATE VARIANT="${name}")
  target_compile_options(${name} PRIVATE -O2 -Wall)
  target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../../il2cpp-vita/gc)  # vita_core_fence.h
  target_link_libraries(${name} ${LIBS})
  if(safe)
    vita_create_self(${name}.self ${name})
  else()
    vita_create_self(${name}.self ${name} UNSAFE)
  endif()
  vita_create_vpk(${name}.vpk ${title} ${name}.self NAME "${name}")
endfunction()

probe(vmprobe_safe RDVM00001 TRUE)
probe(vmprobe_unsafe RDVM00002 FALSE)

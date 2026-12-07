cmake_minimum_required(VERSION 3.16)

if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  if(DEFINED ENV{VITASDK})
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "toolchain file")
  else()
    message(FATAL_ERROR "Please define VITASDK to point to your SDK path!")
  endif()
endif()

project(radical_dn2cpp_vita_test C CXX ASM)
include("$ENV{VITASDK}/share/vita.cmake" REQUIRED)

set(GENERATED "" CACHE PATH "dn2cpp-radical generated C++ dir")
set(TITLE_ID "RDCL00001" CACHE STRING "VPK title ID")
set(RADICAL_NEWLIB_HEAP_MB "16" CACHE STRING "newlib heap size in MB")

if(NOT GENERATED)
  message(FATAL_ERROR "GENERATED is not set")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_EXTENSIONS ON)

include("${DN2CPP_VITA_CMAKE}" REQUIRED)
radical_dn2cpp_generated(dn2cpp_test_gen "${GENERATED}")

add_executable(radical_il2cpp_test "${CMAKE_CURRENT_SOURCE_DIR}/main.cpp")
target_include_directories(radical_il2cpp_test PRIVATE ${RADICAL_DN2CPP_INCLUDES})
target_compile_definitions(radical_il2cpp_test PRIVATE ${RADICAL_DN2CPP_DEFINES} RADICAL_HEAP_MB=${RADICAL_NEWLIB_HEAP_MB})
target_compile_options(radical_il2cpp_test PRIVATE ${RADICAL_DN2CPP_FLAGS} -Wall)
target_link_options(radical_il2cpp_test PRIVATE ${RADICAL_DN2CPP_LINK_OPTIONS}
  -Wl,-Map=${CMAKE_BINARY_DIR}/radical_il2cpp_test.map)
target_link_libraries(radical_il2cpp_test
  -Wl,--start-group dn2cpp_test_gen dn2cpp_vita_runtime dn2cpp_vita_gc -Wl,--end-group
  stdc++ m
  # The whole of pthread: GCC's emulated TLS checks weak pthread_cancel at run time; without
  # whole-archive, thread_local falls back to process-global storage (breaking CondVar's per-thread sema).
  -Wl,--whole-archive pthread -Wl,--no-whole-archive
  ${RADICAL_DN2CPP_SYSTEM_LIBS}
)

# Safe eboot (NOT UNSAFE) so SCE_KERNEL_THREAD_ATTR_VM works on real PS Vita hardware and Vita3K.
vita_create_self(eboot.bin radical_il2cpp_test)
vita_create_vpk(radical_il2cpp_test.vpk ${TITLE_ID} eboot.bin
  VERSION "01.00"
  NAME "Radical dn2cpp Vita test"
)

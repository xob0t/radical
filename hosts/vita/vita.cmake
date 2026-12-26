# The Vita host (radical_vita): the engine with the GXM backend, sceAudioOut and sceCtrl, and the
# engine-only probes of hosts/vita/main.cpp, packed as a VPK. Built with the open vitasdk only:
#   cmake -G Ninja -B build-vita -DCMAKE_TOOLCHAIN_FILE=$VITASDK/share/vita.toolchain.cmake
# (tools/vita-engine/build.sh does this on the Vita host in the vitasdk/vitasdk image).
# Included from the root CMakeLists.txt when the toolchain sets VITA.

include("${VITASDK}/share/vita.cmake" REQUIRED)

set(RADICAL_VITA_TITLEID "RDCL00010" CACHE STRING "Title ID of the engine probe VPK")
set(RADICAL_VITA_VERSION "01.00")

add_executable(radical_vita hosts/vita/main.cpp)
target_link_libraries(radical_vita PRIVATE
  radical_runtime
  radical_probes
  SceGxm_stub
  SceDisplay_stub
  SceCtrl_stub
  SceTouch_stub
  SceAudio_stub
  SceShaccCg_stub
  SceSysmodule_stub
  SceAppMgr_stub
  SceAppUtil_stub
  SceCommonDialog_stub
  SceNpTrophy_stub_weak
  SceNpManager_stub_weak
  # The whole of pthread: libstdc++'s std::thread checks for its weak symbols at run time
  # ("Enable multithreading to use std::thread") and a static link would leave them out.
  -Wl,--whole-archive pthread -Wl,--no-whole-archive
)
target_compile_options(radical_vita PRIVATE -Wall -Wextra -Wno-unused-parameter)
# What the probes may use beyond the device (main.cpp; tools/vita-engine/build.sh --data and --full-cg). Both off by
# default: no game's data, and only a few built-in Cg programs (the full sweep keeps the console's compiler busy for
# minutes, long enough to wedge a real console).
set(RADICAL_VITA_PROBE_DATA "" CACHE STRING "a game's _Data folder inside ux0:radical-data/ for the data probes; empty: none")
option(RADICAL_VITA_PROBE_FULL_CG "compile every built-in Cg program under every keyword set" OFF)
string(FIND "${RADICAL_VITA_PROBE_DATA}" ".." _probe_data_dotdot)
if(RADICAL_VITA_PROBE_DATA AND (NOT RADICAL_VITA_PROBE_DATA MATCHES "^ux0:radical-data/[A-Za-z0-9_./-]+$" OR
                                NOT _probe_data_dotdot EQUAL -1))
  message(FATAL_ERROR "RADICAL_VITA_PROBE_DATA=${RADICAL_VITA_PROBE_DATA} is not a folder inside ux0:radical-data/")
endif()
target_compile_definitions(radical_vita PRIVATE "RADICAL_VITA_PROBE_DATA=\"${RADICAL_VITA_PROBE_DATA}\""
                           $<$<BOOL:${RADICAL_VITA_PROBE_FULL_CG}>:RADICAL_VITA_PROBE_FULL_CG=1>)
# The GXM fill benchmark (hosts/vita/gpu_bench.cpp) in place of the probes: -DRADICAL_VITA_GPU_BENCH=ON.
option(RADICAL_VITA_GPU_BENCH "run the GXM fill benchmark instead of the probes" OFF)
# The GXM submission benchmark (hosts/vita/submit_bench.cpp) in place of the probes: -DRADICAL_VITA_SUBMIT_BENCH=ON.
option(RADICAL_VITA_SUBMIT_BENCH "run the GXM submission benchmark instead of the probes" OFF)
if(RADICAL_VITA_GPU_BENCH AND RADICAL_VITA_SUBMIT_BENCH)
  message(FATAL_ERROR "RADICAL_VITA_GPU_BENCH and RADICAL_VITA_SUBMIT_BENCH are mutually exclusive; enable at most one")
endif()
if(RADICAL_VITA_GPU_BENCH)
  target_sources(radical_vita PRIVATE hosts/vita/gpu_bench.cpp)
  target_compile_definitions(radical_vita PRIVATE RADICAL_VITA_GPU_BENCH=1)
  target_link_libraries(radical_vita PRIVATE ScePower_stub)
endif()
if(RADICAL_VITA_SUBMIT_BENCH)
  target_sources(radical_vita PRIVATE hosts/vita/submit_bench.cpp)
  target_compile_definitions(radical_vita PRIVATE RADICAL_VITA_SUBMIT_BENCH=1)
  target_link_libraries(radical_vita PRIVATE ScePower_stub)
endif()
# Every new thread gets at least 256 KiB of stack (see main.cpp); a link map for size reports.
# __sce_headroom: room after the text segment for the SCE module data vita-elf-create appends;
# without it the link fails at some code sizes ("segment 1 overlaps"), as the game VPK's does.
target_link_options(radical_vita PRIVATE
  -Wl,--wrap=sceKernelCreateThread
  -Wl,--defsym,__sce_headroom=0x10000
  -Wl,-Map=${CMAKE_BINARY_DIR}/radical_vita.map
)
if(RADICAL_VITA_LTO AND RADICAL_VITA_LTO_FLAG)
  # Keep main.cpp (--wrap=sceKernelCreateThread) out of LTO. CMake already passes
  # CMAKE_CXX_FLAGS_<CONFIG> to the link command (so Debug stays Debug and Release stays -O3).
  target_compile_options(radical_vita PRIVATE -fno-lto)
  target_link_options(radical_vita PRIVATE ${RADICAL_VITA_LTO_FLAG})
endif()

# Safe, like the game VPK (game.cmake): a safe eboot loads ur0:data/libshacccg.suprx and reads ux0:radical-data.
vita_create_self(eboot.bin radical_vita)
# A game port's Cg programs, packed as app0:cg/ (tools/vita-engine/build.sh --cg; docs/vita-shaders.md): the folder of
# its cg-programs.txt. The probes load them before the game's shaders.
set(RADICAL_VITA_CG_PROGRAMS "" CACHE PATH "folder of a game port's cg-programs.txt, packed into the probe VPK as app0:cg/")
set(_CG_VPK_FILES)
if(RADICAL_VITA_CG_PROGRAMS)
  if(NOT EXISTS "${RADICAL_VITA_CG_PROGRAMS}/cg-programs.txt")
    message(FATAL_ERROR "RADICAL_VITA_CG_PROGRAMS=${RADICAL_VITA_CG_PROGRAMS} has no cg-programs.txt")
  endif()
  file(GLOB_RECURSE _CG_FILES CONFIGURE_DEPENDS RELATIVE "${RADICAL_VITA_CG_PROGRAMS}" "${RADICAL_VITA_CG_PROGRAMS}/*")
  foreach(f ${_CG_FILES})
    list(APPEND _CG_VPK_FILES FILE "${RADICAL_VITA_CG_PROGRAMS}/${f}" "cg/${f}")
  endforeach()
endif()
vita_create_vpk(radical_vita.vpk ${RADICAL_VITA_TITLEID} eboot.bin
  VERSION ${RADICAL_VITA_VERSION}
  NAME "Radical engine probes"
  ${_CG_VPK_FILES}
)

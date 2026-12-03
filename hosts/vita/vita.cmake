# The Vita host (radical_vita): the engine with the GXM backend, sceAudioOut and sceCtrl, and the
# engine-only probes of hosts/vita/main.cpp, packed as a VPK. Built with the open vitasdk only:
#   cmake -G Ninja -B build-vita -DCMAKE_TOOLCHAIN_FILE=$VITASDK/share/vita.toolchain.cmake
# (tools/vita-engine/build.sh does this on green in the vitasdk/vitasdk image).
# Included from the root CMakeLists.txt when the toolchain sets VITA.

include("${VITASDK}/share/vita.cmake" REQUIRED)

set(RADICAL_VITA_TITLEID "RDCL00010" CACHE STRING "Title ID of the engine probe VPK")
set(RADICAL_VITA_VERSION "01.00")

add_executable(radical_vita hosts/vita/main.cpp)
target_link_libraries(radical_vita PRIVATE
  radical_runtime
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
# Every new thread gets at least 256 KiB of stack (see main.cpp); a link map for size reports.
target_link_options(radical_vita PRIVATE
  -Wl,--wrap=sceKernelCreateThread
  -Wl,-Map=${CMAKE_BINARY_DIR}/radical_vita.map
)

# Safe, like the game VPK (game.cmake): a safe eboot loads ur0:data/libshacccg.suprx and reads ux0:radical-data.
vita_create_self(eboot.bin radical_vita)
vita_create_vpk(radical_vita.vpk ${RADICAL_VITA_TITLEID} eboot.bin
  VERSION ${RADICAL_VITA_VERSION}
  NAME "Radical engine probes"
)

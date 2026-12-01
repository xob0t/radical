# radical_vita_game: a game's IL2CPP output, Unity's libil2cpp and Boehm (il2cpp-vita) and Radical's engine, in one
# VPK. Included from the root CMakeLists.txt when RADICAL_VITA_GAME names a game package, the folder
# tools/recovered/build.py's armv7 package stage writes:
#   cpp/                         il2cpp.exe's C++
#   il2cpp_data/Metadata/...     global-metadata.dat, and Resources/ (the class libraries' texts)
#   radical-game.txt             the host's configuration: title ID, name, data folder (hosts/vita/game_main.cpp)
# Needs UNITY_IL2CPP, as il2cpp-vita does. tools/recovered/vita.py drives this on green (docs/vita-game.md).

include("${VITASDK}/share/vita.cmake" REQUIRED)

set(RADICAL_VITA_HEAP_MB "192" CACHE STRING "newlib heap of the game VPK, MiB (libil2cpp's and the engine's malloc)")
option(RADICAL_VITA_EXTENDED_MEMORY "ask for the extended user memory mode in the SFO (ATTRIBUTE2=12)" ON)

set(_G ${RADICAL_VITA_GAME})
foreach(f cpp il2cpp_data/Metadata/global-metadata.dat radical-game.txt)
  if(NOT EXISTS ${_G}/${f})
    message(FATAL_ERROR "RADICAL_VITA_GAME=${_G} has no ${f}: give the folder build.py's armv7 package stage wrote")
  endif()
endforeach()

# The VPK's title ID and name, from radical-game.txt.
file(STRINGS "${_G}/radical-game.txt" _title_id REGEX "^title_id " ENCODING UTF-8)
file(STRINGS "${_G}/radical-game.txt" _title REGEX "^title " ENCODING UTF-8)
list(LENGTH _title _title_n)
if(_title_n GREATER 1 OR "${_title}" MATCHES ";")
  message(FATAL_ERROR "radical-game.txt: title may not contain ';' or appear more than once")
endif()
string(REGEX REPLACE "^title_id +" "" _title_id "${_title_id}")
string(REGEX REPLACE "^title +" "" _title "${_title}")
if(NOT _title_id MATCHES "^[A-Z][A-Z][A-Z][A-Z][0-9][0-9][0-9][0-9][0-9]$")
  message(FATAL_ERROR "radical-game.txt: title_id '${_title_id}' is not four capital letters and five digits")
endif()
if(NOT _title)
  set(_title "${_title_id}")
endif()
string(LENGTH "${_title}" _title_bytes)
if(_title_bytes GREATER 51)
  message(FATAL_ERROR "radical-game.txt: title '${_title}' is ${_title_bytes} UTF-8 bytes; at most 51 fit in param.sfo STITLE")
endif()

# libil2cpp, Boehm and the platform layer. Their thread-creation wrap is the program's only one: every pthread gets
# SCE_KERNEL_THREAD_ATTR_VM and at least 256 KiB of stack. The engine's own threads (audio output, the mixer's
# streamer, the texture pack's loader) never run managed code and skip it (runtime/core/native_thread.h): ordinary
# attributes, 256 KiB of stack.
set(RADICAL_MIN_THREAD_STACK_KB 256)
include(${CMAKE_SOURCE_DIR}/il2cpp-vita/il2cpp.cmake)
radical_il2cpp_generated(radical_game_code ${_G}/cpp)

add_executable(radical_vita_game hosts/vita/game_main.cpp hosts/vita/il2cpp_static.cpp)
target_compile_definitions(radical_vita_game PRIVATE RADICAL_VITA_HEAP_MB=${RADICAL_VITA_HEAP_MB}
  RADICAL_GC_WRITE_BARRIERS=${RADICAL_IL2CPP_WRITE_BARRIERS})
target_compile_options(radical_vita_game PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_options(radical_vita_game PRIVATE ${RADICAL_IL2CPP_LINK_OPTIONS} -Wl,--wrap=abort
  -Wl,-Map=${CMAKE_BINARY_DIR}/radical_vita_game.map)
target_link_libraries(radical_vita_game PRIVATE
  radical_runtime
  -Wl,--start-group radical_game_code il2cpp_vm il2cpp_vita_os vita_gc -Wl,--end-group
  SceGxm_stub SceDisplay_stub SceCtrl_stub SceTouch_stub SceAudio_stub SceShaccCg_stub SceSysmodule_stub
  SceAppUtil_stub SceAppMgr_stub ScePower_stub
  stdc++ m
  # The whole of pthread: libstdc++'s std::thread checks for its weak symbols at run time.
  -Wl,--whole-archive pthread -Wl,--no-whole-archive
  ${RADICAL_IL2CPP_SYSTEM_LIBS}
)

# Safe, not UNSAFE: on a console the kernel refuses SCE_KERNEL_THREAD_ATTR_VM to an UNSAFE eboot (0x8002000E), and the
# GC stops threads with the ForVM calls, which need it (docs/vita-il2cpp.md, "On a console"). A safe eboot still loads
# ur0:data/libshacccg.suprx and reads and writes ux0:data and ux0:radical-data.
vita_create_self(eboot.bin radical_vita_game)
file(GLOB_RECURSE _DATA_FILES RELATIVE ${_G}/il2cpp_data ${_G}/il2cpp_data/*)
list(FILTER _DATA_FILES EXCLUDE REGEX "(^|/)\\.")
set(_VPK_FILES FILE ${_G}/radical-game.txt radical-game.txt)
foreach(f ${_DATA_FILES})
  list(APPEND _VPK_FILES FILE ${_G}/il2cpp_data/${f} il2cpp_data/${f})
endforeach()
if(RADICAL_VITA_EXTENDED_MEMORY)
  # More user main memory than the default 256 MiB (the 109 MiB expansion).
  set(VITA_MKSFOEX_FLAGS "${VITA_MKSFOEX_FLAGS} -d ATTRIBUTE2=12")
endif()
vita_create_vpk(radical_vita_game.vpk ${_title_id} eboot.bin
  VERSION "01.00"
  NAME "${_title}"
  ${_VPK_FILES}
)

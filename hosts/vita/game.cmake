# radical_vita_game: a game's AOT C++ output (either il2cpp.exe + Unity's libil2cpp, or Radical's clean-room
# dn2cpp + upstream MIT bdwgc) and Radical's engine, in one safe PS Vita VPK.
# Included from the root CMakeLists.txt when RADICAL_VITA_GAME names a game package:
#   cpp/                         generated C++ (il2cpp.exe or tools/dn2cpp-radical)
#   il2cpp_data/Metadata/...     global-metadata.dat + Resources/ (required for RADICAL_AOT_BACKEND=il2cpp only)
#   radical-game.txt             the host's configuration: title ID, name, data folder (hosts/vita/game_main.cpp)
#
# Select backend via -DRADICAL_AOT_BACKEND=il2cpp (default, needs UNITY_IL2CPP) or
# -DRADICAL_AOT_BACKEND=dn2cpp (MIT clean-room, needs DN2CPP_ROOT, zero Unity sources).

include("${VITASDK}/share/vita.cmake" REQUIRED)

set(RADICAL_AOT_BACKEND "il2cpp" CACHE STRING "AOT runtime backend: il2cpp | dn2cpp")
set(RADICAL_VITA_HEAP_MB "192" CACHE STRING "newlib heap of the game VPK, MiB (runtime and engine malloc)")
option(RADICAL_VITA_EXTENDED_MEMORY "ask for the extended user memory mode in the SFO (ATTRIBUTE2=12)" ON)

if(NOT RADICAL_AOT_BACKEND STREQUAL "il2cpp" AND NOT RADICAL_AOT_BACKEND STREQUAL "dn2cpp")
  message(FATAL_ERROR "RADICAL_AOT_BACKEND=${RADICAL_AOT_BACKEND}: expected il2cpp or dn2cpp")
endif()

set(_G ${RADICAL_VITA_GAME})
set(_REQ_FILES cpp radical-game.txt)
if(RADICAL_AOT_BACKEND STREQUAL "il2cpp")
  list(APPEND _REQ_FILES il2cpp_data/Metadata/global-metadata.dat)
endif()
foreach(f ${_REQ_FILES})
  if(NOT EXISTS ${_G}/${f})
    message(FATAL_ERROR "RADICAL_VITA_GAME=${_G} has no ${f}")
  endif()
endforeach()

# The VPK's title ID and name, from radical-game.txt.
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
if(NOT _title)
  set(_title "${_title_id}")
endif()
string(LENGTH "${_title}" _title_bytes)
if(_title_bytes GREATER 51)
  message(FATAL_ERROR "radical-game.txt: title '${_title}' is ${_title_bytes} UTF-8 bytes; at most 51 fit in param.sfo STITLE")
endif()
if(_short_title)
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
if(RADICAL_AOT_BACKEND STREQUAL "dn2cpp")
  include(${CMAKE_SOURCE_DIR}/runtime/dn2cpp/dn2cpp_vita.cmake)
  radical_dn2cpp_generated(radical_game_code ${_G}/cpp)
  set(_AOT_LIBS radical_game_code dn2cpp_vita_runtime dn2cpp_vita_gc)
  set(_AOT_LINK_OPTIONS ${RADICAL_DN2CPP_LINK_OPTIONS})
  set(_AOT_SYSTEM_LIBS ${RADICAL_DN2CPP_SYSTEM_LIBS})
  set(_AOT_WRITE_BARRIERS 0)
else()
  include(${CMAKE_SOURCE_DIR}/il2cpp-vita/il2cpp.cmake)
  radical_il2cpp_generated(radical_game_code ${_G}/cpp)
  set(_AOT_LIBS radical_game_code il2cpp_vm il2cpp_vita_os vita_gc)
  set(_AOT_LINK_OPTIONS ${RADICAL_IL2CPP_LINK_OPTIONS})
  set(_AOT_SYSTEM_LIBS ${RADICAL_IL2CPP_SYSTEM_LIBS})
  set(_AOT_WRITE_BARRIERS ${RADICAL_IL2CPP_WRITE_BARRIERS})
endif()

add_executable(radical_vita_game hosts/vita/game_main.cpp hosts/vita/il2cpp_static.cpp)
target_compile_definitions(radical_vita_game PRIVATE RADICAL_VITA_HEAP_MB=${RADICAL_VITA_HEAP_MB}
  RADICAL_GC_WRITE_BARRIERS=${_AOT_WRITE_BARRIERS})
target_compile_options(radical_vita_game PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_options(radical_vita_game PRIVATE ${_AOT_LINK_OPTIONS} -Wl,--wrap=abort
  -Wl,-Map=${CMAKE_BINARY_DIR}/radical_vita_game.map)
target_link_libraries(radical_vita_game PRIVATE
  radical_runtime
  -Wl,--start-group ${_AOT_LIBS} -Wl,--end-group
  SceGxm_stub SceDisplay_stub SceCtrl_stub SceTouch_stub SceAudio_stub SceShaccCg_stub SceSysmodule_stub
  SceAppUtil_stub SceAppMgr_stub ScePower_stub
  stdc++ m
  # The whole of pthread: libstdc++'s std::thread checks for its weak symbols at run time.
  -Wl,--whole-archive pthread -Wl,--no-whole-archive
  ${_AOT_SYSTEM_LIBS}
)

# Safe, not UNSAFE: on a console the kernel refuses SCE_KERNEL_THREAD_ATTR_VM to an UNSAFE eboot (0x8002000E), and the
# GC stops threads with the ForVM calls, which need it (docs/vita-il2cpp.md, "On a console"). A safe eboot still loads
# ur0:data/libshacccg.suprx and reads and writes ux0:data and ux0:radical-data.
vita_create_self(eboot.bin radical_vita_game)
set(_VPK_FILES FILE ${_G}/radical-game.txt radical-game.txt)
if(EXISTS ${_G}/il2cpp_data)
  file(GLOB_RECURSE _DATA_FILES RELATIVE ${_G}/il2cpp_data ${_G}/il2cpp_data/*)
  list(FILTER _DATA_FILES EXCLUDE REGEX "(^|/)\\.")
  foreach(f ${_DATA_FILES})
    list(APPEND _VPK_FILES FILE ${_G}/il2cpp_data/${f} il2cpp_data/${f})
  endforeach()
endif()
if(RADICAL_VITA_EXTENDED_MEMORY)
  # More user main memory than the default 256 MiB (the 109 MiB expansion).
  set(VITA_MKSFOEX_FLAGS "${VITA_MKSFOEX_FLAGS} -d ATTRIBUTE2=12")
endif()
if(_short_title)
  # Override only param.sfo STITLE (home-screen bubble label) while keeping NAME "${_title}" for TITLE.
  string(REPLACE "\\" "\\\\" _short_title_esc "${_short_title}")
  string(REPLACE "\"" "\\\"" _short_title_esc "${_short_title_esc}")
  set(VITA_MKSFOEX_FLAGS "${VITA_MKSFOEX_FLAGS} -s \"STITLE=${_short_title_esc}\"")
endif()
vita_create_vpk(radical_vita_game.vpk ${_title_id} eboot.bin
  VERSION "01.00"
  NAME "${_title}"
  ${_VPK_FILES}
)

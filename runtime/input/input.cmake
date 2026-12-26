# Input (Unity's legacy Input manager, the PC's keyboard, mouse and XInput pads, the replay
# script), frame pacing and time, and Screen/Cursor/window behaviour, with their icalls.
# Included from the root CMakeLists.txt after radical_runtime is defined.

target_sources(radical_runtime PRIVATE
  runtime/input/input.cpp
  runtime/input/script.cpp
  runtime/player/screen.cpp
  runtime/player/timing.cpp
  runtime/bindings/input.cpp
  runtime/bindings/screen.cpp
)
if(WIN32)
  target_sources(radical_runtime PRIVATE
    runtime/input/window_win32.cpp
    runtime/input/xinput_win32.cpp
  )
  target_link_libraries(radical_runtime PUBLIC winmm)
elseif(VITA)
  target_sources(radical_runtime PRIVATE runtime/input/input_vita.cpp)  # sceCtrl and sceTouch
elseif(RADICAL_SWITCH)
  target_sources(radical_runtime PRIVATE runtime/input/input_switch.cpp)
elseif(RADICAL_LINUX_X64)
  target_sources(radical_runtime PRIVATE runtime/input/input_headless.cpp)  # null devices + RADICAL_INPUT_SCRIPT
endif()

if(WIN32 OR RADICAL_LINUX_X64)
  # The root defines radical_add_test after including the runtime modules.
  cmake_language(DEFER CALL radical_add_test switch_input
    SOURCES runtime/input/tests/switch_input_test.cpp runtime/input/input_switch.cpp
            runtime/input/input.cpp runtime/input/script.cpp
    INCLUDES runtime/input/tests LIBS radical_log)
  cmake_language(DEFER CALL add_test NAME switch_input_hidden COMMAND radical_switch_input_test hidden)
  cmake_language(DEFER CALL add_test NAME switch_input_script COMMAND radical_switch_input_test script)
endif()

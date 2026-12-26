# Audio: FSB5 decoding, the mixer and its outputs (runtime/audio), the engine glue and the audio
# icalls, plus the radical-audio test tool. Included from the root CMakeLists.txt after
# radical_runtime is defined.

include(FetchContent)
# libogg and libvorbis (Xiph.Org, BSD-3-Clause), fetched at pinned release commits, not vendored.
# libvorbis decodes FSB5 Vorbis, and its encoder rebuilds the Vorbis setup headers FSB5 leaves
# out (see decoder.h). Their own CMake projects aren't used: SOURCE_SUBDIR names a directory
# without a CMakeLists.txt, so MakeAvailable only downloads, and the sources are built below.
radical_fetch_declare(xiph_ogg
  GIT_REPOSITORY https://github.com/xiph/ogg.git
  GIT_TAG be05b13e98b048f0b5a0f5fa8ce514d56db5f822  # v1.3.6
  SOURCE_SUBDIR radical-no-cmake
)
radical_fetch_declare(xiph_vorbis
  GIT_REPOSITORY https://github.com/xiph/vorbis.git
  GIT_TAG 0657aee69dec8508a0011f47f3b69d7538e9d262  # v1.3.7
  SOURCE_SUBDIR radical-no-cmake
)
FetchContent_MakeAvailable(xiph_ogg xiph_vorbis)

# libogg's configure step normally writes ogg/config_types.h.
set(RADICAL_OGG_CONFIG_DIR ${CMAKE_CURRENT_BINARY_DIR}/xiph_config)
file(WRITE ${RADICAL_OGG_CONFIG_DIR}/ogg/config_types.h.new
"#ifndef __CONFIG_TYPES_H__
#define __CONFIG_TYPES_H__
#include <stdint.h>
typedef int16_t ogg_int16_t;
typedef uint16_t ogg_uint16_t;
typedef int32_t ogg_int32_t;
typedef uint32_t ogg_uint32_t;
typedef int64_t ogg_int64_t;
typedef uint64_t ogg_uint64_t;
#endif
")
file(COPY_FILE ${RADICAL_OGG_CONFIG_DIR}/ogg/config_types.h.new ${RADICAL_OGG_CONFIG_DIR}/ogg/config_types.h ONLY_IF_DIFFERENT)

set(V ${xiph_vorbis_SOURCE_DIR}/lib)
add_library(radical_vorbis STATIC
  ${xiph_ogg_SOURCE_DIR}/src/bitwise.c
  ${xiph_ogg_SOURCE_DIR}/src/framing.c
  # decoder
  ${V}/lookup.c ${V}/block.c ${V}/codebook.c ${V}/envelope.c ${V}/floor0.c ${V}/floor1.c ${V}/info.c ${V}/lpc.c
  ${V}/lsp.c ${V}/mapping0.c ${V}/mdct.c ${V}/registry.c ${V}/res0.c ${V}/sharedbook.c ${V}/smallft.c
  ${V}/synthesis.c ${V}/window.c ${V}/psy.c ${V}/bitrate.c ${V}/analysis.c
  # encoder setup (header rebuild only), and its headers packed without the encoder's state
  ${V}/vorbisenc.c
  ${CMAKE_CURRENT_LIST_DIR}/vorbis_setup.c
)
target_include_directories(radical_vorbis SYSTEM PUBLIC
  ${RADICAL_OGG_CONFIG_DIR} ${xiph_ogg_SOURCE_DIR}/include ${xiph_vorbis_SOURCE_DIR}/include)
target_include_directories(radical_vorbis PRIVATE ${V})
target_compile_options(radical_vorbis PRIVATE -w)

# The portable core and the platform's device output.
add_library(radical_audio STATIC
  runtime/audio/fsb5.cpp
  runtime/audio/bank_io.cpp
  runtime/audio/decoder.cpp
  runtime/audio/clip.cpp
  runtime/audio/mixer.cpp
  runtime/audio/reverb.cpp
  runtime/audio/output.cpp
)
if(WIN32)
  target_sources(radical_audio PRIVATE runtime/audio/output_wasapi.cpp)
  target_link_libraries(radical_audio PUBLIC ole32)
elseif(VITA)
  target_sources(radical_audio PRIVATE runtime/audio/output_vita.cpp)  # sceAudioOut
  target_link_libraries(radical_audio PUBLIC SceAudio_stub)
elseif(RADICAL_SWITCH)
  target_sources(radical_audio PRIVATE runtime/audio/output_switch.cpp)
endif()
target_include_directories(radical_audio PUBLIC ${CMAKE_CURRENT_LIST_DIR}/..)
target_link_libraries(radical_audio PUBLIC radical_vorbis radical_serialize radical_log radical_native_thread)
target_compile_options(radical_audio PRIVATE -Wall -Wextra -Wno-unused-parameter)
find_package(Threads REQUIRED)
target_link_libraries(radical_audio PUBLIC Threads::Threads)

target_sources(radical_runtime PRIVATE
  runtime/audio/audio.cpp
  runtime/audio/audio_mixer.cpp
  runtime/bindings/audio.cpp
  runtime/bindings/audio_mixer.cpp
)
target_link_libraries(radical_runtime PUBLIC radical_audio)

if(VITA OR RADICAL_SWITCH)
  return()  # radical-audio is a PC tool
endif()

# Run the real mixer against simulated audout on the host. Give this test's device factory
# its own name so it can link alongside the host's factory in radical_audio.
cmake_language(DEFER CALL radical_add_test switch_audio
  SOURCES runtime/audio/tests/switch_audio_test.cpp runtime/audio/output_switch.cpp
  INCLUDES runtime/audio/tests LIBS radical_audio DEFINES make_device_output=make_switch_test_output
  COMPILE_OPTIONS -Wno-unused-parameter)

# radical-audio: codec census, decoding clips to raw float for comparisons, seek/stream checks.
add_executable(radical-audio hosts/audio/main.cpp)
target_link_libraries(radical-audio PRIVATE radical_audio)
target_compile_options(radical-audio PRIVATE -Wall -Wextra -Wno-unused-parameter)
if(WIN32)
  target_link_options(radical-audio PRIVATE -static)
endif()

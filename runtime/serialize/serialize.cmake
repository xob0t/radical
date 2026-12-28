# The serialized-file loader (runtime/serialize) and its dump tool (hosts/dump).
# Included from the root CMakeLists.txt after radical_log is defined and before radical_runtime.

include(FetchContent)
# LZ4 (lib/: BSD 2-Clause), the reference library: UnityFS bundle blocks, shader blobs, and
# texture pack pages are decoded with its bounds-checked LZ4_decompress_safe / LZ4_decompress_safe_partial.
# Its release tag, pinned by commit, not vendored. Only lib/lz4.c is built (the block format; no frames, no HC).
radical_fetch_declare(lz4
  GIT_REPOSITORY https://github.com/lz4/lz4.git
  GIT_TAG ebb370ca83af193212df4dcbadcc5d87bc0de2f0  # v1.10.0
  SOURCE_SUBDIR lib/no-cmake  # the repository's CMake project (build/cmake) isn't used
)
FetchContent_MakeAvailable(lz4)
add_library(radical_lz4 STATIC ${lz4_SOURCE_DIR}/lib/lz4.c)
target_include_directories(radical_lz4 SYSTEM PUBLIC ${lz4_SOURCE_DIR}/lib)

add_library(radical_serialize STATIC
  runtime/serialize/io.cpp
  runtime/serialize/pooled_fs.cpp
  runtime/serialize/block_cache.cpp
  runtime/serialize/typetree.cpp
  runtime/serialize/schema.cpp
  runtime/serialize/serialized_file.cpp
  runtime/serialize/value.cpp
  runtime/serialize/program.cpp
  runtime/serialize/classes.cpp
  runtime/serialize/asset_db.cpp
  runtime/serialize/bundle.cpp
)
if(VITA)
  target_sources(radical_serialize PRIVATE runtime/serialize/io_vita.cpp)  # sceIo
endif()
target_include_directories(radical_serialize PUBLIC ${CMAKE_CURRENT_LIST_DIR}/..)
target_link_libraries(radical_serialize PUBLIC radical_log radical_lz4)
target_compile_options(radical_serialize PRIVATE -Wall -Wextra)
if(VITA OR RADICAL_SWITCH)
  return()  # radical-dump is a PC tool
endif()

add_executable(radical-dump
  hosts/dump/main.cpp
)
target_link_libraries(radical-dump PRIVATE radical_serialize)
target_compile_options(radical-dump PRIVATE -Wall -Wextra)
if(WIN32)
  target_link_options(radical-dump PRIVATE -static)
endif()

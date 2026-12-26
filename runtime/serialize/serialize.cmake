# The serialized-file loader (runtime/serialize) and its dump tool (hosts/dump).
# Included from the root CMakeLists.txt after radical_log is defined and before radical_runtime.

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
target_link_libraries(radical_serialize PUBLIC radical_log)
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

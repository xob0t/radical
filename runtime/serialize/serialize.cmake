# The serialized-file loader (runtime/serialize) and its dump tool (hosts/dump).
# Included from the root CMakeLists.txt before radical_runtime is defined.
#
# radical_serialize uses runtime/core/log.h but does not compile log.cpp: whoever links it
# provides the log functions (radical_runtime does; radical-dump compiles its own copy).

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
target_compile_options(radical_serialize PRIVATE -Wall -Wextra)
if(VITA)
  return()  # radical-dump is a PC tool
endif()

add_executable(radical-dump
  hosts/dump/main.cpp
  runtime/core/log.cpp
)
target_link_libraries(radical-dump PRIVATE radical_serialize radical_native_thread)  # core/log.cpp's writer
target_compile_options(radical-dump PRIVATE -Wall -Wextra)
if(WIN32)
  target_link_options(radical-dump PRIVATE -static)
endif()

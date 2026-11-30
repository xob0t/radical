# The PC renderer: the portable device interface (runtime/gfx), its D3D11 backend with the
# Win32 window, the render-side native objects and drawing (runtime/render), and their icalls.
# Included from the root CMakeLists.txt after radical_runtime is defined.

include(FetchContent)
# stb_image / stb_image_write (public domain or MIT), fetched at a pinned commit, not vendored.
# Fetched with git rather than as an archive: CMake builds without a CA bundle can't verify
# GitHub's certificate, git can.
FetchContent_Declare(stb
  GIT_REPOSITORY https://github.com/nothings/stb.git
  GIT_TAG 6b5799bae8a1fe3792691ef4b72ae26434c3e799
)
FetchContent_MakeAvailable(stb)  # header-only: no CMakeLists, so this only downloads it
# Wuffs (Apache-2.0), the PNG decoder for ImageConversion.LoadImage: about twice as fast as
# stb_image on T2D's 4096x4096 atlases. Its release-only mirror, at a pinned tag, not vendored.
FetchContent_Declare(wuffs
  GIT_REPOSITORY https://github.com/google/wuffs-mirror-release-c.git
  GIT_TAG v0.3.6
  GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(wuffs)  # a single C file: nothing to build on its own
# LZ4 (lib/: BSD 2-Clause), the reference library: texture pack pages stored as LZ4 blocks are
# decoded with its bounds-checked LZ4_decompress_safe (render/texture_pack_preload.h). Its release
# tag, pinned by commit, not vendored. Only lib/lz4.c is built (the block format; no frames, no HC).
FetchContent_Declare(lz4
  GIT_REPOSITORY https://github.com/lz4/lz4.git
  GIT_TAG ebb370ca83af193212df4dcbadcc5d87bc0de2f0  # v1.10.0
  SOURCE_SUBDIR lib/no-cmake  # the repository's CMake project (build/cmake) isn't used
)
FetchContent_MakeAvailable(lz4)
add_library(radical_lz4 STATIC ${lz4_SOURCE_DIR}/lib/lz4.c)
target_include_directories(radical_lz4 SYSTEM PUBLIC ${lz4_SOURCE_DIR}/lib)
target_link_libraries(radical_runtime PUBLIC radical_lz4)

target_sources(radical_runtime PRIVATE
  runtime/gfx/device.cpp
  runtime/render/texture_budget.cpp
  runtime/render/texture_pack.cpp
  runtime/render/texture_pack_check.cpp
  runtime/render/texture_pack_manifest.cpp
  runtime/render/texture_pack_file.cpp
  runtime/render/texture_pack_preload.cpp
  runtime/render/dxbc_scan.cpp
  runtime/render/formats.cpp
  runtime/render/geometry_pool.cpp
  runtime/render/image.cpp
  runtime/render/material.cpp
  runtime/render/mesh.cpp
  runtime/render/probe.cpp
  runtime/render/program_source.cpp
  runtime/render/vita_programs.cpp
  runtime/render/properties.cpp
  runtime/render/renderer.cpp
  runtime/render/shader.cpp
  runtime/render/texture.cpp
  runtime/bindings/graphics.cpp
  runtime/bindings/texture.cpp
  runtime/bindings/mesh.cpp
  runtime/bindings/material.cpp
  runtime/bindings/shader.cpp
  runtime/bindings/gl.cpp
)
set_source_files_properties(runtime/render/image.cpp PROPERTIES INCLUDE_DIRECTORIES "${stb_SOURCE_DIR};${wuffs_SOURCE_DIR}/release/c")
# The batcher repeats the vertex program's world-position arithmetic exactly: no fused mul-adds.
set_source_files_properties(runtime/render/renderer.cpp PROPERTIES COMPILE_OPTIONS "-ffp-contract=off")

if(WIN32)
  target_sources(radical_runtime PRIVATE runtime/gfx/d3d11/device_d3d11.cpp)
  target_link_libraries(radical_runtime PUBLIC d3d11 dxgi)
elseif(VITA)
  target_sources(radical_runtime PRIVATE
    runtime/gfx/gxm/device_gxm.cpp
    runtime/gfx/gxm/shader_compiler.cpp
  )
endif()

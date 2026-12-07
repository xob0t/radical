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
# xxHash (BSD 2-Clause): XXH3-128 identifies a texture pack's sources by their encoded bytes
# (manifest format 6, core/xxh3.h). The release tag, pinned by commit, not vendored. Only xxhash.c
# is built; its CMake project isn't used. lz4's lib/ has an xxhash.h of its own (0.6, no XXH3), so
# xxHash's folder is on no one's include path but this library's: the rest of Radical calls
# core/xxh3.h.
FetchContent_Declare(xxhash
  GIT_REPOSITORY https://github.com/Cyan4973/xxHash.git
  GIT_TAG e626a72bc2321cd320e953a0ccf1584cad60f363  # v0.8.3
  SOURCE_SUBDIR no-cmake  # no such folder: nothing of the repository's own build is configured
)
FetchContent_MakeAvailable(xxhash)
add_library(radical_xxhash STATIC ${xxhash_SOURCE_DIR}/xxhash.c ${CMAKE_SOURCE_DIR}/runtime/core/xxh3.cpp)
target_include_directories(radical_xxhash BEFORE PRIVATE ${xxhash_SOURCE_DIR})
# Every public symbol prefixed (radical_XXH3_128bits, ...): any third-party library linked into the
# host may ship an unprefixed xxhash.c with the same names. tests/core/xxhash_link_test.cpp checks
# the two coexist cleanly.
target_compile_definitions(radical_xxhash PRIVATE XXH_NAMESPACE=radical_)
target_include_directories(radical_xxhash PUBLIC ${CMAKE_SOURCE_DIR}/runtime)
target_link_libraries(radical_runtime PUBLIC radical_xxhash)

# bcdec (MIT or the Unlicense, single header): decodes BC1-BC7 blocks on the CPU for a device that can't sample a
# texture's block format or size (render/bc_decode.h; GXM has no BC7, and its block formats need power-of-two sides).
# Pinned by commit, not vendored.
FetchContent_Declare(bcdec
  GIT_REPOSITORY https://github.com/iOrange/bcdec.git
  GIT_TAG 80859ed3b7afb1c527a2a99d70c61457bea72d0c
)
FetchContent_MakeAvailable(bcdec)  # header-only
set_source_files_properties(runtime/render/bc_decode.cpp PROPERTIES INCLUDE_DIRECTORIES "${bcdec_SOURCE_DIR}"
  COMPILE_OPTIONS "-Wno-unused-function")  # the decoders not called (BC2, BC6H)

target_sources(radical_runtime PRIVATE
  runtime/gfx/device.cpp
  runtime/gfx/threaded_device.cpp
  runtime/gfx/gxm/shader_cache.cpp
  runtime/render/bc_decode.cpp
  runtime/render/texture_budget.cpp
  runtime/render/texture_pack.cpp
  runtime/render/texture_pack_manifest.cpp
  runtime/render/texture_pack_file.cpp
  runtime/render/texture_pack_preload.cpp
  runtime/render/texture_subst.cpp
  runtime/render/texture_subst_manifest.cpp
  runtime/render/dxbc_scan.cpp
  runtime/render/crunch.cpp
  runtime/render/formats.cpp
  runtime/render/geometry_pool.cpp
  runtime/render/image.cpp
  runtime/render/material.cpp
  runtime/render/mesh.cpp
  runtime/render/mesh_decode.cpp
  runtime/render/line.cpp
  runtime/bindings/line.cpp
  runtime/render/program_source.cpp
  runtime/render/builtin_cg.cpp
  runtime/render/properties.cpp
  runtime/render/renderer.cpp
  runtime/render/ring_space.cpp
  runtime/render/shader.cpp
  runtime/render/sprite.cpp
  runtime/render/tilemap.cpp
  runtime/render/texture.cpp
  runtime/render/ui.cpp
  runtime/bindings/graphics.cpp
  runtime/bindings/texture.cpp
  runtime/bindings/mesh.cpp
  runtime/bindings/material.cpp
  runtime/bindings/shader.cpp
  runtime/bindings/sprite.cpp
  runtime/bindings/tilemap.cpp
  runtime/bindings/ui.cpp
  runtime/bindings/gl.cpp
  runtime/bindings/radical.cpp
)
set_source_files_properties(runtime/render/image.cpp PROPERTIES INCLUDE_DIRECTORIES "${stb_SOURCE_DIR};${wuffs_SOURCE_DIR}/release/c")
# The batcher repeats the vertex program's world-position arithmetic exactly: no fused mul-adds.
set_source_files_properties(runtime/render/renderer.cpp PROPERTIES COMPILE_OPTIONS "-ffp-contract=off")

if(WIN32)
  target_sources(radical_runtime PRIVATE runtime/gfx/d3d11/device_d3d11.cpp)
  target_link_libraries(radical_runtime PUBLIC d3d11 dxgi)
  set(RADICAL_HAS_GPU TRUE)
elseif(VITA)
  target_sources(radical_runtime PRIVATE
    runtime/gfx/gxm/device_gxm.cpp
    runtime/gfx/gxm/shader_compiler.cpp
  )
  set(RADICAL_HAS_GPU TRUE)
elseif(RADICAL_LINUX_X64)
  target_sources(radical_runtime PRIVATE runtime/gfx/null/device_null.cpp)
  set(RADICAL_HAS_GPU FALSE)
endif()

# The PC renderer: the portable device interface (runtime/gfx), its D3D11 backend with the
# Win32 window, the render-side native objects and drawing (runtime/render), and their icalls.
# Included from the root CMakeLists.txt after radical_runtime is defined.

include(FetchContent)
# stb_image / stb_image_write (public domain or MIT), fetched at a pinned commit, not vendored.
# Fetched with git rather than as an archive: CMake builds without a CA bundle can't verify
# GitHub's certificate, git can.
radical_fetch_declare(stb
  GIT_REPOSITORY https://github.com/nothings/stb.git
  GIT_TAG 6b5799bae8a1fe3792691ef4b72ae26434c3e799
)
FetchContent_MakeAvailable(stb)  # header-only: no CMakeLists, so this only downloads it
# Wuffs (Apache-2.0), the PNG decoder for ImageConversion.LoadImage: about twice as fast as
# stb_image on T2D's 4096x4096 atlases. Its release-only mirror, at a pinned tag, not vendored.
radical_fetch_declare(wuffs
  GIT_REPOSITORY https://github.com/google/wuffs-mirror-release-c.git
  GIT_TAG v0.3.6
  GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(wuffs)  # a single C file: nothing to build on its own
# LZ4 (lib/: BSD 2-Clause), the reference library: texture pack pages stored as LZ4 blocks are
# decoded with its bounds-checked LZ4_decompress_safe (render/texture_pack_preload.h). Its release
# tag, pinned by commit, not vendored. Only lib/lz4.c is built (the block format; no frames, no HC).
radical_fetch_declare(lz4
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
radical_fetch_declare(xxhash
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
radical_fetch_declare(bcdec
  GIT_REPOSITORY https://github.com/iOrange/bcdec.git
  GIT_TAG 80859ed3b7afb1c527a2a99d70c61457bea72d0c
)
FetchContent_MakeAvailable(bcdec)  # header-only
set_source_files_properties(runtime/render/bc_decode.cpp PROPERTIES INCLUDE_DIRECTORIES "${bcdec_SOURCE_DIR}"
  COMPILE_OPTIONS "-Wno-unused-function")  # the decoders not called (BC2, BC6H)

target_sources(radical_runtime PRIVATE
  runtime/gfx/device.cpp
  runtime/gfx/gpu_cost.cpp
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
  runtime/render/draw_log.cpp
  runtime/render/formats.cpp
  runtime/render/geometry_pool.cpp
  runtime/render/image.cpp
  runtime/render/lighting.cpp
  runtime/render/lightmap.cpp
  runtime/render/material.cpp
  runtime/render/shader_catalog.cpp
  runtime/render/mesh.cpp
  runtime/render/mesh_decode.cpp
  runtime/render/primitive_mesh.cpp
  runtime/render/skinning.cpp
  runtime/render/line.cpp
  runtime/bindings/line.cpp
  runtime/render/program_source.cpp
  runtime/render/builtin_cg.cpp
  runtime/render/properties.cpp
  runtime/render/batching.cpp
  runtime/render/pass_binding.cpp
  runtime/render/legacy_prepass.cpp
  runtime/render/legacy_shadow.cpp
  runtime/render/renderer.cpp
  runtime/render/ring_space.cpp
  runtime/render/scene_collect.cpp
  runtime/render/scene_prewarm.cpp
  runtime/render/shader.cpp
  runtime/render/sprite.cpp
  runtime/render/visibility.cpp
  runtime/render/tilemap.cpp
  runtime/render/texture.cpp
  runtime/render/ui.cpp
  runtime/bindings/graphics.cpp
  runtime/bindings/texture.cpp
  runtime/bindings/system_info.cpp
  runtime/gfx/caps.cpp
  runtime/bindings/mesh.cpp
  runtime/bindings/material.cpp
  runtime/bindings/shader.cpp
  runtime/bindings/sprite.cpp
  runtime/bindings/tilemap.cpp
  runtime/bindings/ui.cpp
  runtime/bindings/gl.cpp
  runtime/bindings/light.cpp
  runtime/bindings/lightmap.cpp
  runtime/bindings/radical.cpp
)
set_source_files_properties(runtime/render/image.cpp PROPERTIES INCLUDE_DIRECTORIES "${stb_SOURCE_DIR};${wuffs_SOURCE_DIR}/release/c")
# The batcher repeats the vertex program's world-position arithmetic exactly: no fused mul-adds.
set_source_files_properties(runtime/render/renderer.cpp runtime/render/batching.cpp runtime/render/pass_binding.cpp
                            PROPERTIES COMPILE_OPTIONS "-ffp-contract=off")

if(WIN32)
  target_sources(radical_runtime PRIVATE runtime/gfx/d3d11/device_d3d11.cpp)
  target_link_libraries(radical_runtime PUBLIC d3d11 dxgi)
  set(RADICAL_HAS_GPU TRUE)
elseif(VITA)
  target_sources(radical_runtime PRIVATE
    runtime/gfx/gxm/device_gxm.cpp
    runtime/gfx/gxm/shader_compiler.cpp
  )
  # sceDmacMemcpy (device_gxm.cpp: RADICAL_GXM_IMAGE_COPY=dmac, the copy bench).
  target_link_libraries(radical_runtime PUBLIC SceKernelDmacMgr_stub)
  set(RADICAL_HAS_GPU TRUE)
elseif(RADICAL_SWITCH)
  set(RADICAL_SWITCH_DXVK_DIR "" CACHE PATH "Prefix containing static Switch DXVK and NVK")
  if(RADICAL_SWITCH_DXVK_DIR)
    include(hosts/switch/dxvk.cmake)
  else()
    target_sources(radical_runtime PRIVATE runtime/gfx/null/device_null.cpp)
  endif()
elseif(RADICAL_LINUX_X64)
  set(RADICAL_DXVK_NATIVE_DIR "" CACHE PATH "Prefix containing DXVK-native headers (include/native/...) and libdxvk_d3d11/libdxvk_dxgi")
  set(_dxvk_found FALSE)
  if(RADICAL_DXVK_NATIVE_DIR)
    find_library(_dxvk_d3d11 NAMES dxvk_d3d11 d3d11 PATHS "${RADICAL_DXVK_NATIVE_DIR}/lib" "${RADICAL_DXVK_NATIVE_DIR}/lib/x86_64-linux-gnu" "${RADICAL_DXVK_NATIVE_DIR}/lib64" NO_DEFAULT_PATH)
    find_library(_dxvk_dxgi NAMES dxvk_dxgi dxgi PATHS "${RADICAL_DXVK_NATIVE_DIR}/lib" "${RADICAL_DXVK_NATIVE_DIR}/lib/x86_64-linux-gnu" "${RADICAL_DXVK_NATIVE_DIR}/lib64" NO_DEFAULT_PATH)
    if(_dxvk_d3d11 AND _dxvk_dxgi)
      set(_dxvk_found TRUE)
      get_filename_component(_dxvk_lib_dir "${_dxvk_d3d11}" DIRECTORY)
      set(_dxvk_inc_dirs)
      set(_dxvk_found_d3d11_h FALSE)
      foreach(_sub IN ITEMS
        "include/dxvk"
        "include/dxvk/directx"
        "include/dxvk/windows"
        "include/native/directx"
        "include/native/windows"
        "include/native"
        "include/dxvk/native/directx"
        "include/dxvk/native/windows"
        "include/dxvk/native"
        "include")
        if(EXISTS "${RADICAL_DXVK_NATIVE_DIR}/${_sub}")
          list(APPEND _dxvk_inc_dirs "${RADICAL_DXVK_NATIVE_DIR}/${_sub}")
          if(EXISTS "${RADICAL_DXVK_NATIVE_DIR}/${_sub}/d3d11.h")
            set(_dxvk_found_d3d11_h TRUE)
          endif()
        endif()
      endforeach()
      if(NOT _dxvk_found_d3d11_h)
        message(FATAL_ERROR
          "RADICAL_DXVK_NATIVE_DIR=${RADICAL_DXVK_NATIVE_DIR} found libraries (${_dxvk_d3d11}), "
          "but d3d11.h was not found under ${_dxvk_inc_dirs}")
      endif()
      target_sources(radical_runtime PRIVATE runtime/gfx/d3d11/device_d3d11.cpp)
      target_include_directories(radical_runtime SYSTEM PRIVATE ${_dxvk_inc_dirs})
      target_compile_definitions(radical_runtime PRIVATE RADICAL_DXVK_NATIVE=1)
      target_link_libraries(radical_runtime PUBLIC "${_dxvk_d3d11}" "${_dxvk_dxgi}")
      # Use DT_RPATH (--disable-new-dtags) so transitive deps (libdxvk_d3d11 -> libdxvk_dxgi) resolve both
      # beside the executable ($ORIGIN, for shipped binaries) and from the build-time DXVK prefix.
      target_link_options(radical_runtime PUBLIC
        "-Wl,--disable-new-dtags"
        "-Wl,-rpath,$ORIGIN"
        "-Wl,-rpath,${_dxvk_lib_dir}")
      set(RADICAL_HAS_GPU TRUE)
      message(STATUS "Radical Linux GPU backend: DXVK-native (${_dxvk_d3d11})")
    else()
      message(FATAL_ERROR "RADICAL_DXVK_NATIVE_DIR=${RADICAL_DXVK_NATIVE_DIR} specified, but libdxvk_d3d11/libdxvk_dxgi not found")
    endif()
  else()
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
      pkg_check_modules(_dxvk_pkg QUIET dxvk-d3d11 dxvk-dxgi)
      if(_dxvk_pkg_FOUND)
        set(_dxvk_found TRUE)
        target_sources(radical_runtime PRIVATE runtime/gfx/d3d11/device_d3d11.cpp)
        target_include_directories(radical_runtime SYSTEM PRIVATE ${_dxvk_pkg_INCLUDE_DIRS})
        target_compile_definitions(radical_runtime PRIVATE RADICAL_DXVK_NATIVE=1)
        target_link_directories(radical_runtime PUBLIC ${_dxvk_pkg_LIBRARY_DIRS})
        target_link_libraries(radical_runtime PUBLIC ${_dxvk_pkg_LINK_LIBRARIES})
        target_link_options(radical_runtime PUBLIC "-Wl,--disable-new-dtags" "-Wl,-rpath,$ORIGIN")
        foreach(_d IN LISTS _dxvk_pkg_LIBRARY_DIRS)
          target_link_options(radical_runtime PUBLIC "-Wl,-rpath,${_d}")
        endforeach()
        set(RADICAL_HAS_GPU TRUE)
        message(STATUS "Radical Linux GPU backend: DXVK-native (pkg-config)")
      endif()
    endif()
  endif()
  if(NOT _dxvk_found)
    target_sources(radical_runtime PRIVATE runtime/gfx/null/device_null.cpp)
    set(RADICAL_HAS_GPU FALSE)
    message(STATUS "Radical Linux GPU backend: null (pass -DRADICAL_DXVK_NATIVE_DIR=<prefix> for DXVK-native D3D11)")
  endif()
endif()

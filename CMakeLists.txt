cmake_minimum_required(VERSION 3.20)
project(radical C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

if(VITA)
  # newlib hides POSIX and GNU declarations (fseeko, strnlen) under strict -std=c++17.
  add_compile_definitions(_GNU_SOURCE)
  enable_language(ASM)  # the icall thunks (runtime/scripting/stubs_arm.S)
  # A game's code from IL2CPP (hosts/vita/game.cmake) instead of the engine probes: the folder the recovered
  # pipeline's armv7 package stage wrote (tools/recovered/build.py --arch armv7; docs/vita-game.md).
  set(RADICAL_VITA_GAME "" CACHE PATH "a game package (cpp/, il2cpp_data/, game.txt) to build into a VPK")
endif()

# The serialized-file loader and its dump tool. Kept in its own file so it can grow on its own.
include(runtime/serialize/serialize.cmake OPTIONAL)

# The engine, shared by every host. An OBJECT library, so icall registrations in files nothing
# else references still get linked.
add_library(radical_runtime OBJECT
  runtime/core/log.cpp
  runtime/core/language.cpp
  runtime/core/object.cpp
  runtime/core/sha256.cpp
  runtime/core/profile.cpp
  runtime/scripting/il2cpp_api.cpp
  runtime/scripting/managed.cpp
  runtime/scripting/icalls.cpp
  runtime/scripting/abi.cpp
  runtime/scripting/gc.cpp
  runtime/player/bench.cpp
  runtime/player/player.cpp
  runtime/player/player_loop.cpp
  runtime/player/runtime_init.cpp
  runtime/player/report.cpp
  runtime/player/test_calls.cpp
  runtime/player/stats.cpp
  runtime/player/frame_record.cpp
  runtime/bindings/core.cpp
  runtime/bindings/playables.cpp
  runtime/bindings/camera.cpp
  runtime/bindings/box_collider.cpp
  runtime/bindings/application.cpp
  runtime/bindings/math.cpp
  runtime/core/unity_math.cpp
)
if(WIN32)
  # Win64-only: the icall thunks (x86-64 machine code and SEH-annotated asm).
  # trace.cpp reads the thunks' saved Win64 argument registers, so it is Win64-only too.
  target_sources(radical_runtime PRIVATE runtime/scripting/stubs_win64.cpp runtime/scripting/trace.cpp
                 runtime/core/platform_win32.cpp runtime/core/trophy_win32.cpp)
elseif(VITA)
  # 32-bit ARM icall thunks that carry the icall's index (no trace: trace.cpp reads Win64 registers).
  target_sources(radical_runtime PRIVATE runtime/core/platform_vita.cpp runtime/core/trophy_vita.cpp
                 runtime/scripting/stubs_arm.cpp runtime/scripting/stubs_arm.S)
endif()
target_include_directories(radical_runtime PUBLIC runtime)
if(WIN32)
  target_link_libraries(radical_runtime PUBLIC psapi)  # GetProcessMemoryInfo (player/stats)
endif()
target_compile_options(radical_runtime PRIVATE -Wall -Wextra -Wno-unused-parameter)

# Engine threads that never run managed code (core/native_thread.h): the audio library's and the
# texture pack loader's. On the Vita they aren't VM threads, so every Vita link with this library
# wraps sceKernelCreateThread (hosts/vita/vita.cmake, runtime/dn2cpp/dn2cpp_vita.cmake).
add_library(radical_native_thread STATIC runtime/core/native_thread.cpp)
target_include_directories(radical_native_thread PUBLIC runtime)
target_compile_options(radical_native_thread PRIVATE -Wall -Wextra)
find_package(Threads REQUIRED)
target_link_libraries(radical_native_thread PUBLIC Threads::Threads)
target_link_libraries(radical_runtime PUBLIC radical_native_thread)

# Areas that grow on their own add their sources here with target_sources(radical_runtime ...).
include(runtime/assets/assets.cmake OPTIONAL)   # loaded scenes and assets, Resources, prefs
include(runtime/render/render.cmake OPTIONAL)   # window, gfx device, render objects, drawing
include(runtime/input/input.cmake OPTIONAL)     # input, frame pacing, screen and window behaviour
include(runtime/audio/audio.cmake OPTIONAL)     # FSB5 decoding, the mixer, outputs, audio icalls
include(runtime/animation/animation.cmake OPTIONAL)  # the Animator: clips, state machines, events
include(runtime/physics2d/physics2d.cmake OPTIONAL)  # Physics2D over Box2D, its icalls
include(runtime/particles/particles.cmake OPTIONAL)  # ParticleSystem: simulation, drawing, icalls

if(WIN32)
  # The PC host: runs the game's own GameAssembly.dll.
  add_executable(radical hosts/pc/main.cpp)
  target_link_libraries(radical PRIVATE radical_runtime)
  target_compile_options(radical PRIVATE -Wall -Wextra -Wno-unused-parameter)
  target_link_options(radical PRIVATE -static -municode)
  # Unit tests of pure engine code (ctest --test-dir build).
  enable_testing()
  add_executable(radical_language_test tests/core/language_test.cpp runtime/core/language.cpp)
  target_include_directories(radical_language_test PRIVATE runtime)
  target_compile_options(radical_language_test PRIVATE -Wall -Wextra)
  target_link_options(radical_language_test PRIVATE -static)
  add_test(NAME language COMMAND radical_language_test)
  add_executable(radical_abi_test tests/scripting/abi_test.cpp runtime/scripting/abi.cpp)
  target_include_directories(radical_abi_test PRIVATE runtime)
  target_compile_options(radical_abi_test PRIVATE -Wall -Wextra)
  target_link_options(radical_abi_test PRIVATE -static)
  add_test(NAME abi COMMAND radical_abi_test)
  add_executable(radical_gc_rules_test tests/scripting/gc_rules_test.cpp)
  target_include_directories(radical_gc_rules_test PRIVATE runtime)
  target_compile_options(radical_gc_rules_test PRIVATE -Wall -Wextra)
  target_link_options(radical_gc_rules_test PRIVATE -static)
  add_test(NAME gc_rules COMMAND radical_gc_rules_test)
  # The pure-C pieces of dn2cpp's PS Vita GC platform layer (runtime/dn2cpp/gc): stop-the-world flag and heap arena.
  add_executable(radical_vita_gc_test tests/dn2cpp/vita_gc_test.cpp)
  target_include_directories(radical_vita_gc_test PRIVATE runtime)
  target_compile_options(radical_vita_gc_test PRIVATE -Wall -Wextra)
  target_link_options(radical_vita_gc_test PRIVATE -static)
  add_test(NAME vita_gc COMMAND radical_vita_gc_test)
  # The missed-barrier check (runtime/dn2cpp/gc/barrier_verify.inc) on upstream bdwgc, built as PC dn2cpp builds
  # build it (runtime/dn2cpp/dn2cpp_gc_pc.c). Needs a dn2cpp checkout for bdwgc (work/dn2cpp by default).
  set(RADICAL_TEST_DN2CPP_ROOT "${CMAKE_SOURCE_DIR}/work/dn2cpp" CACHE PATH "dn2cpp checkout for the GC tests")
  if(EXISTS "${RADICAL_TEST_DN2CPP_ROOT}/third_party/bdwgc-upstream/extra/gc.c")
    set(_bdwgc "${RADICAL_TEST_DN2CPP_ROOT}/third_party/bdwgc-upstream")
    add_executable(radical_gc_verify_test tests/dn2cpp/gc_verify_test.c runtime/dn2cpp/dn2cpp_gc_pc.c)
    target_include_directories(radical_gc_verify_test PRIVATE runtime/dn2cpp "${_bdwgc}" "${_bdwgc}/include")
    target_compile_definitions(radical_gc_verify_test PRIVATE GC_THREADS GC_BUILTIN_ATOMIC NO_EXECUTE_PERMISSION
      MANUAL_VDB GC_NOT_DLL)
    target_compile_options(radical_gc_verify_test PRIVATE -O1)
    target_link_options(radical_gc_verify_test PRIVATE -static)
    add_test(NAME gc_verify COMMAND radical_gc_verify_test)
    if(EXISTS "${RADICAL_TEST_DN2CPP_ROOT}/runtime/core/dn2cpp.h")
      add_executable(radical_invoke_valuetype_test tests/dn2cpp/invoke_valuetype_test.cpp
                     runtime/dn2cpp/dn2cpp_gc_pc.c)
      target_include_directories(radical_invoke_valuetype_test PRIVATE runtime/dn2cpp
                                 "${RADICAL_TEST_DN2CPP_ROOT}/runtime/core" "${_bdwgc}" "${_bdwgc}/include")
      target_compile_definitions(radical_invoke_valuetype_test PRIVATE DN2CPP_USE_BOEHM_GC GC_THREADS GC_BUILTIN_ATOMIC
                                 NO_EXECUTE_PERMISSION MANUAL_VDB GC_NOT_DLL)
      target_compile_options(radical_invoke_valuetype_test PRIVATE -O1)
      target_link_options(radical_invoke_valuetype_test PRIVATE -static)
      add_test(NAME invoke_valuetype COMMAND radical_invoke_valuetype_test)
    endif()
  endif()
  add_executable(radical_texture_pack_manifest_test tests/core/texture_pack_manifest_test.cpp
                 runtime/render/texture_pack_manifest.cpp runtime/render/texture_pack_file.cpp runtime/core/sha256.cpp)
  target_include_directories(radical_texture_pack_manifest_test PRIVATE runtime)
  target_link_libraries(radical_texture_pack_manifest_test PRIVATE radical_xxhash)
  target_compile_options(radical_texture_pack_manifest_test PRIVATE -Wall -Wextra)
  target_link_options(radical_texture_pack_manifest_test PRIVATE -static)
  add_test(NAME texture_pack_manifest COMMAND radical_texture_pack_manifest_test)
  add_executable(radical_texture_subst_manifest_test tests/core/texture_subst_manifest_test.cpp
                 runtime/render/texture_subst_manifest.cpp)
  target_include_directories(radical_texture_subst_manifest_test PRIVATE runtime)
  target_compile_options(radical_texture_subst_manifest_test PRIVATE -Wall -Wextra)
  target_link_options(radical_texture_subst_manifest_test PRIVATE -static)
  add_test(NAME texture_subst_manifest COMMAND radical_texture_subst_manifest_test)
  # Radical's xxHash (namespaced) and a plain xxhash.c, as another library linked into the same program (a game's
  # GameAssembly.dll, a native plugin) builds one: every object of radical_xxhash is linked (--whole-archive), so a
  # symbol both define would fail the link.
  add_executable(radical_xxhash_link_test tests/core/xxhash_link_test.cpp ${xxhash_SOURCE_DIR}/xxhash.c)
  target_include_directories(radical_xxhash_link_test PRIVATE runtime ${xxhash_SOURCE_DIR})
  target_link_libraries(radical_xxhash_link_test PRIVATE -Wl,--whole-archive radical_xxhash -Wl,--no-whole-archive)
  target_compile_options(radical_xxhash_link_test PRIVATE -Wall -Wextra)
  target_link_options(radical_xxhash_link_test PRIVATE -static)
  add_test(NAME xxhash_link COMMAND radical_xxhash_link_test)
  add_executable(radical_texture_pack_preload_test tests/core/texture_pack_preload_test.cpp
                 runtime/render/texture_pack_preload.cpp runtime/render/texture_pack_file.cpp runtime/core/sha256.cpp)
  target_include_directories(radical_texture_pack_preload_test PRIVATE runtime)
  target_link_libraries(radical_texture_pack_preload_test PRIVATE radical_native_thread radical_lz4)
  target_compile_options(radical_texture_pack_preload_test PRIVATE -Wall -Wextra)
  target_link_options(radical_texture_pack_preload_test PRIVATE -static)
  add_test(NAME texture_pack_preload COMMAND radical_texture_pack_preload_test)
  add_executable(radical_texture_budget_test tests/core/texture_budget_test.cpp runtime/render/texture_budget.cpp)
  target_include_directories(radical_texture_budget_test PRIVATE runtime)
  target_compile_options(radical_texture_budget_test PRIVATE -Wall -Wextra)
  target_link_options(radical_texture_budget_test PRIVATE -static)
  add_test(NAME texture_budget COMMAND radical_texture_budget_test)
  add_executable(radical_exception_table_test tests/scripting/exception_table_test.cpp)
  target_include_directories(radical_exception_table_test PRIVATE runtime)
  target_compile_options(radical_exception_table_test PRIVATE -Wall -Wextra)
  target_link_options(radical_exception_table_test PRIVATE -static)
  add_test(NAME exception_table COMMAND radical_exception_table_test)
  add_executable(radical_unity_math_test tests/core/unity_math_test.cpp runtime/core/unity_math.cpp)
  target_include_directories(radical_unity_math_test PRIVATE runtime)
  target_compile_options(radical_unity_math_test PRIVATE -Wall -Wextra)
  target_link_options(radical_unity_math_test PRIVATE -static)
  add_test(NAME unity_math COMMAND radical_unity_math_test)
  add_executable(radical_frame_record_test tests/core/frame_record_test.cpp runtime/player/frame_record.cpp)
  target_include_directories(radical_frame_record_test PRIVATE runtime)
  target_link_libraries(radical_frame_record_test PRIVATE radical_native_thread)
  target_compile_options(radical_frame_record_test PRIVATE -Wall -Wextra)
  target_link_options(radical_frame_record_test PRIVATE -static)
  add_test(NAME frame_record COMMAND radical_frame_record_test WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  add_executable(radical_bench_test tests/core/bench_test.cpp)
  target_include_directories(radical_bench_test PRIVATE runtime)
  target_compile_options(radical_bench_test PRIVATE -Wall -Wextra)
  target_link_options(radical_bench_test PRIVATE -static)
  add_test(NAME bench COMMAND radical_bench_test)
  add_executable(radical_win32_shim_logic_test tests/core/win32_shim_logic_test.cpp)
  target_include_directories(radical_win32_shim_logic_test PRIVATE runtime)
  target_compile_options(radical_win32_shim_logic_test PRIVATE -Wall -Wextra)
  target_link_options(radical_win32_shim_logic_test PRIVATE -static)
  add_test(NAME win32_shim_logic COMMAND radical_win32_shim_logic_test)
  # The Vita shim itself, compiled on the host so its non-sceIo paths stay buildable.
  add_library(radical_win32_shim_host_check OBJECT runtime/dn2cpp/dn2cpp_win32_vita_shim.cpp)
  target_include_directories(radical_win32_shim_host_check PRIVATE runtime/dn2cpp)
  target_compile_options(radical_win32_shim_host_check PRIVATE -Wall -Wextra -Wno-unused-function)
  add_executable(radical_log_test tests/core/log_test.cpp runtime/core/log.cpp)
  target_include_directories(radical_log_test PRIVATE runtime)
  target_link_libraries(radical_log_test PRIVATE radical_native_thread)
  target_compile_options(radical_log_test PRIVATE -Wall -Wextra)
  target_link_options(radical_log_test PRIVATE -static)
  add_test(NAME log COMMAND radical_log_test WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  add_executable(radical_profile_frame_test tests/core/profile_frame_test.cpp runtime/core/profile.cpp runtime/core/log.cpp)
  target_include_directories(radical_profile_frame_test PRIVATE runtime)
  target_link_libraries(radical_profile_frame_test PRIVATE radical_native_thread)
  target_compile_options(radical_profile_frame_test PRIVATE -Wall -Wextra)
  target_link_options(radical_profile_frame_test PRIVATE -static)
  add_test(NAME profile_frame COMMAND radical_profile_frame_test)
  add_executable(radical_wake_signal_test tests/core/wake_signal_test.cpp)
  target_include_directories(radical_wake_signal_test PRIVATE runtime)
  target_link_libraries(radical_wake_signal_test PRIVATE radical_native_thread)
  target_compile_options(radical_wake_signal_test PRIVATE -Wall -Wextra)
  target_link_options(radical_wake_signal_test PRIVATE -static)
  add_test(NAME wake_signal COMMAND radical_wake_signal_test)
  add_executable(radical_ring_space_test tests/core/ring_space_test.cpp runtime/render/ring_space.cpp)
  target_include_directories(radical_ring_space_test PRIVATE runtime)
  target_compile_options(radical_ring_space_test PRIVATE -Wall -Wextra)
  target_link_options(radical_ring_space_test PRIVATE -static)
  add_test(NAME ring_space COMMAND radical_ring_space_test)
  add_executable(radical_pc_unwind_test tests/core/pc_unwind_test.cpp)
  target_include_directories(radical_pc_unwind_test PRIVATE hosts runtime)
  target_compile_options(radical_pc_unwind_test PRIVATE -Wall -Wextra)
  target_link_options(radical_pc_unwind_test PRIVATE -static)
  add_test(NAME pc_unwind COMMAND radical_pc_unwind_test)
  add_executable(radical_object_test tests/core/object_test.cpp runtime/core/object.cpp runtime/core/log.cpp
                 runtime/core/profile.cpp runtime/core/platform_win32.cpp runtime/core/language.cpp)
  target_include_directories(radical_object_test PRIVATE runtime)
  target_link_libraries(radical_object_test PRIVATE radical_native_thread winmm)
  target_compile_options(radical_object_test PRIVATE -Wall -Wextra)
  target_link_options(radical_object_test PRIVATE -static)
  add_test(NAME object COMMAND radical_object_test)
  add_executable(radical_serialize_read_cache_test tests/serialize/read_cache_test.cpp runtime/core/log.cpp)
  target_include_directories(radical_serialize_read_cache_test PRIVATE runtime)
  target_link_libraries(radical_serialize_read_cache_test PRIVATE radical_serialize radical_native_thread)
  target_compile_options(radical_serialize_read_cache_test PRIVATE -Wall -Wextra)
  target_link_options(radical_serialize_read_cache_test PRIVATE -static)
  add_test(NAME serialize_read_cache COMMAND radical_serialize_read_cache_test)
  add_executable(radical_settings_test tests/serialize/settings_test.cpp runtime/assets/settings.cpp runtime/core/log.cpp)
  target_include_directories(radical_settings_test PRIVATE runtime)
  target_link_libraries(radical_settings_test PRIVATE radical_serialize radical_native_thread)
  target_compile_options(radical_settings_test PRIVATE -Wall -Wextra)
  target_link_options(radical_settings_test PRIVATE -static)
  add_test(NAME settings COMMAND radical_settings_test)
  add_executable(radical_gxm_memory_test tests/core/gxm_memory_test.cpp)
  target_include_directories(radical_gxm_memory_test PRIVATE runtime)
  target_compile_options(radical_gxm_memory_test PRIVATE -Wall -Wextra)
  target_link_options(radical_gxm_memory_test PRIVATE -static)
  add_test(NAME gxm_memory COMMAND radical_gxm_memory_test)
  add_executable(radical_trophy_test tests/core/trophy_test.cpp runtime/core/trophy_win32.cpp runtime/core/log.cpp)
  target_include_directories(radical_trophy_test PRIVATE runtime)
  target_link_libraries(radical_trophy_test PRIVATE radical_native_thread)
  target_compile_options(radical_trophy_test PRIVATE -Wall -Wextra)
  target_link_options(radical_trophy_test PRIVATE -static)
  add_test(NAME trophy COMMAND radical_trophy_test)
  add_executable(radical_fsb5_audio_test tests/audio/fsb5_audio_test.cpp runtime/core/log.cpp)
  target_include_directories(radical_fsb5_audio_test PRIVATE runtime)
  target_link_libraries(radical_fsb5_audio_test PRIVATE radical_audio)
  target_compile_options(radical_fsb5_audio_test PRIVATE -Wall -Wextra -Wno-unused-parameter)
  target_link_options(radical_fsb5_audio_test PRIVATE -static)
  add_test(NAME fsb5_audio COMMAND radical_fsb5_audio_test)
  add_executable(radical_cg_programs_test tests/render/cg_programs_test.cpp runtime/render/program_source.cpp
                 runtime/render/builtin_cg.cpp runtime/core/sha256.cpp runtime/core/log.cpp)
  target_include_directories(radical_cg_programs_test PRIVATE runtime)
  target_link_libraries(radical_cg_programs_test PRIVATE radical_serialize radical_native_thread)
  target_compile_options(radical_cg_programs_test PRIVATE -Wall -Wextra)
  target_link_options(radical_cg_programs_test PRIVATE -static)
  add_test(NAME cg_programs COMMAND radical_cg_programs_test WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  # Shader parameter layout: vector widths however Unity wrote them.
  add_executable(radical_shader_params_test tests/render/shader_params_test.cpp)
  target_link_libraries(radical_shader_params_test PRIVATE radical_runtime)
  target_compile_options(radical_shader_params_test PRIVATE -Wall -Wextra)
  target_link_options(radical_shader_params_test PRIVATE -static)
  add_test(NAME shader_params COMMAND radical_shader_params_test)
  # Object lifetime rules of the player (wrappers of retired objects, scene unload reachability, activeSceneChanged),
  # against the whole engine with no managed runtime loaded.
  # SpriteMask's stencil rules: which bit a mask range gets, which test a masked renderer gets.
  add_executable(radical_sprite_mask_test tests/render/sprite_mask_test.cpp)
  target_link_libraries(radical_sprite_mask_test PRIVATE radical_runtime)
  target_compile_options(radical_sprite_mask_test PRIVATE -Wall -Wextra)
  target_link_options(radical_sprite_mask_test PRIVATE -static)
  add_test(NAME sprite_mask COMMAND radical_sprite_mask_test)
  add_executable(radical_scene_lifetime_test tests/player/scene_lifetime_test.cpp)
  target_link_libraries(radical_scene_lifetime_test PRIVATE radical_runtime)
  target_compile_options(radical_scene_lifetime_test PRIVATE -Wall -Wextra)
  target_link_options(radical_scene_lifetime_test PRIVATE -static)
  add_test(NAME scene_lifetime COMMAND radical_scene_lifetime_test WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  # LayerMask.NameToLayer / LayerToName and the obsolete GameObject.active.
  add_executable(radical_layers_active_test tests/core/layers_active_test.cpp)
  target_link_libraries(radical_layers_active_test PRIVATE radical_runtime)
  target_compile_options(radical_layers_active_test PRIVATE -Wall -Wextra)
  target_link_options(radical_layers_active_test PRIVATE -static)
  add_test(NAME layers_active COMMAND radical_layers_active_test WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  # BoxCollider (3D) as data: ClosestPoint under a transformed box, and its icalls.
  add_executable(radical_box_collider_test tests/core/box_collider_test.cpp)
  target_link_libraries(radical_box_collider_test PRIVATE radical_runtime)
  target_compile_options(radical_box_collider_test PRIVATE -Wall -Wextra)
  target_link_options(radical_box_collider_test PRIVATE -static)
  add_test(NAME box_collider COMMAND radical_box_collider_test WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  # A PlayableDirector's PlayableGraph handle and root speed, against the whole engine with no managed runtime loaded.
  add_executable(radical_director_test tests/player/director_test.cpp)
  target_link_libraries(radical_director_test PRIVATE radical_runtime)
  target_compile_options(radical_director_test PRIVATE -Wall -Wextra)
  target_link_options(radical_director_test PRIVATE -static)
  add_test(NAME director COMMAND radical_director_test WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  # Deterministic frame time (RADICAL_FIXED_DT): a constant unscaled step whatever timeScale is.
  add_executable(radical_timing_test tests/player/timing_test.cpp)
  target_link_libraries(radical_timing_test PRIVATE radical_runtime)
  target_compile_options(radical_timing_test PRIVATE -Wall -Wextra)
  target_link_options(radical_timing_test PRIVATE -static)
  add_test(NAME timing COMMAND radical_timing_test WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  # Real-time pacing for a hidden window: no vblank wait in the present, the loop holds the rate.
  add_executable(radical_hidden_pacing_test tests/player/hidden_pacing_test.cpp)
  target_link_libraries(radical_hidden_pacing_test PRIVATE radical_runtime)
  target_compile_options(radical_hidden_pacing_test PRIVATE -Wall -Wextra)
  target_link_options(radical_hidden_pacing_test PRIVATE -static)
  add_test(NAME hidden_pacing COMMAND radical_hidden_pacing_test WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  # The PlayerLoop walk (the game's systems between Radical's phases) and RuntimeInitializeOnLoads.json's order.
  # GameObject.SendMessage and MonoBehaviour.OnCancellationTokenCreated without a managed runtime.
  add_executable(radical_send_message_test tests/player/send_message_test.cpp)
  target_link_libraries(radical_send_message_test PRIVATE radical_runtime)
  target_compile_options(radical_send_message_test PRIVATE -Wall -Wextra)
  target_link_options(radical_send_message_test PRIVATE -static)
  add_test(NAME send_message COMMAND radical_send_message_test WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  add_executable(radical_player_loop_test tests/player/player_loop_test.cpp)
  target_link_libraries(radical_player_loop_test PRIVATE radical_runtime)
  target_compile_options(radical_player_loop_test PRIVATE -Wall -Wextra)
  target_link_options(radical_player_loop_test PRIVATE -static)
  add_test(NAME player_loop COMMAND radical_player_loop_test WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  # OnRectTransformDimensionsChange: who gets it on a resize, an animated size, a reparent and a canvas scale change.
  # Camera point conversions: world to viewport and screen, aspect, viewport rect and target texture.
  add_executable(radical_camera_convert_test tests/render/camera_convert_test.cpp)
  target_link_libraries(radical_camera_convert_test PRIVATE radical_runtime)
  target_compile_options(radical_camera_convert_test PRIVATE -Wall -Wextra)
  target_link_options(radical_camera_convert_test PRIVATE -static)
  add_test(NAME camera_convert COMMAND radical_camera_convert_test WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  # RenderTexture.graphicsFormat of pooled targets and SystemInfo.graphicsUVStartsAtTop.
  add_executable(radical_rt_format_test tests/render/rt_format_test.cpp)
  target_link_libraries(radical_rt_format_test PRIVATE radical_runtime)
  target_compile_options(radical_rt_format_test PRIVATE -Wall -Wextra)
  target_link_options(radical_rt_format_test PRIVATE -static)
  add_test(NAME rt_format COMMAND radical_rt_format_test WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  # Camera.allowHDR and the half-float target an HDR camera with image effects draws into (hidden window).
  add_executable(radical_camera_hdr_test tests/render/camera_hdr_test.cpp)
  target_link_libraries(radical_camera_hdr_test PRIVATE radical_runtime)
  target_compile_options(radical_camera_hdr_test PRIVATE -Wall -Wextra)
  target_link_options(radical_camera_hdr_test PRIVATE -static)
  add_test(NAME camera_hdr COMMAND radical_camera_hdr_test WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  # Shader variant selection: exact matches, and a multi_compile set's default keyword no material enables.
  add_executable(radical_variant_select_test tests/render/variant_select_test.cpp)
  target_link_libraries(radical_variant_select_test PRIVATE radical_runtime)
  target_compile_options(radical_variant_select_test PRIVATE -Wall -Wextra)
  target_link_options(radical_variant_select_test PRIVATE -static)
  add_test(NAME variant_select COMMAND radical_variant_select_test)
  # GrabPass's device side: the back buffer and a render target copied mid-frame (hidden window).
  add_executable(radical_grab_test tests/render/grab_test.cpp)
  target_link_libraries(radical_grab_test PRIVATE radical_runtime)
  target_compile_options(radical_grab_test PRIVATE -Wall -Wextra)
  target_link_options(radical_grab_test PRIVATE -static)
  add_test(NAME grab COMMAND radical_grab_test WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  add_executable(radical_rect_dimensions_test tests/render/rect_dimensions_test.cpp)
  target_link_libraries(radical_rect_dimensions_test PRIVATE radical_runtime)
  target_compile_options(radical_rect_dimensions_test PRIVATE -Wall -Wextra)
  target_link_options(radical_rect_dimensions_test PRIVATE -static)
  add_test(NAME rect_dimensions COMMAND radical_rect_dimensions_test WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  # Canvas.renderMode and worldCamera of a nested canvas are its root's.
  add_executable(radical_canvas_nested_test tests/render/canvas_nested_test.cpp)
  target_link_libraries(radical_canvas_nested_test PRIVATE radical_runtime)
  target_compile_options(radical_canvas_nested_test PRIVATE -Wall -Wextra)
  target_link_options(radical_canvas_nested_test PRIVATE -static)
  add_test(NAME canvas_nested COMMAND radical_canvas_nested_test WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  # Camera lens icalls (clip planes, physical properties, lens shift) and the projection.
  add_executable(radical_camera_lens_test tests/render/camera_lens_test.cpp)
  target_link_libraries(radical_camera_lens_test PRIVATE radical_runtime)
  target_compile_options(radical_camera_lens_test PRIVATE -Wall -Wextra)
  target_link_options(radical_camera_lens_test PRIVATE -static)
  add_test(NAME camera_lens COMMAND radical_camera_lens_test WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  # AudioSource icalls: timeSamples and the 3D settings (bindings/audio.cpp).
  add_executable(radical_audio_source_icalls_test tests/audio/audio_source_icalls_test.cpp)
  target_link_libraries(radical_audio_source_icalls_test PRIVATE radical_runtime)
  target_compile_options(radical_audio_source_icalls_test PRIVATE -Wall -Wextra)
  target_link_options(radical_audio_source_icalls_test PRIVATE -static)
  add_test(NAME audio_source_icalls COMMAND radical_audio_source_icalls_test WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  # localToWorldMatrix counts every ancestor of a deep chain (render/renderer.h transform_local_to_world).
  add_executable(radical_deep_transform_test tests/render/deep_transform_test.cpp)
  target_link_libraries(radical_deep_transform_test PRIVATE radical_runtime)
  target_compile_options(radical_deep_transform_test PRIVATE -Wall -Wextra)
  target_link_options(radical_deep_transform_test PRIVATE -static)
  add_test(NAME deep_transform COMMAND radical_deep_transform_test WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  # Transform.LookAt (bindings/core.cpp).
  add_executable(radical_transform_look_at_test tests/core/transform_look_at_test.cpp)
  target_link_libraries(radical_transform_look_at_test PRIVATE radical_runtime)
  target_compile_options(radical_transform_look_at_test PRIVATE -Wall -Wextra)
  target_link_options(radical_transform_look_at_test PRIVATE -static)
  add_test(NAME transform_look_at COMMAND radical_transform_look_at_test WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  # LineRenderer's strip and icalls (render/line.h).
  add_executable(radical_line_test tests/render/line_test.cpp)
  target_link_libraries(radical_line_test PRIVATE radical_runtime)
  target_compile_options(radical_line_test PRIVATE -Wall -Wextra)
  target_link_options(radical_line_test PRIVATE -static)
  add_test(NAME line_renderer COMMAND radical_line_test WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  # Mesh assets from a synthetic serialized mesh (render/mesh_decode.h).
  add_executable(radical_mesh_decode_test tests/render/mesh_decode_test.cpp)
  target_link_libraries(radical_mesh_decode_test PRIVATE radical_runtime)
  target_compile_options(radical_mesh_decode_test PRIVATE -Wall -Wextra)
  target_link_options(radical_mesh_decode_test PRIVATE -static)
  add_test(NAME mesh_decode COMMAND radical_mesh_decode_test WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  add_executable(radical_ugui_sprite_test tests/render/ugui_sprite_test.cpp)
  target_link_libraries(radical_ugui_sprite_test PRIVATE radical_runtime)
  target_compile_options(radical_ugui_sprite_test PRIVATE -Wall -Wextra)
  target_link_options(radical_ugui_sprite_test PRIVATE -static)
  add_test(NAME ugui_sprite COMMAND radical_ugui_sprite_test WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  add_executable(radical_tilemap_test tests/render/tilemap_test.cpp)
  target_link_libraries(radical_tilemap_test PRIVATE radical_runtime)
  target_compile_options(radical_tilemap_test PRIVATE -Wall -Wextra)
  target_link_options(radical_tilemap_test PRIVATE -static)
  add_test(NAME tilemap COMMAND radical_tilemap_test WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  # Texture substitution against the engine: binding to the data, own-texel checks, names, readable assets.
  add_executable(radical_sprite_tiled_test tests/render/sprite_tiled_test.cpp)
  target_link_libraries(radical_sprite_tiled_test PRIVATE radical_runtime)
  target_compile_options(radical_sprite_tiled_test PRIVATE -Wall -Wextra)
  target_link_options(radical_sprite_tiled_test PRIVATE -static)
  add_test(NAME sprite_tiled COMMAND radical_sprite_tiled_test WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  add_executable(radical_texture_subst_test tests/render/texture_subst_test.cpp)
  target_link_libraries(radical_texture_subst_test PRIVATE radical_runtime)
  target_compile_options(radical_texture_subst_test PRIVATE -Wall -Wextra)
  target_link_options(radical_texture_subst_test PRIVATE -static)
  add_test(NAME texture_subst COMMAND radical_texture_subst_test WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  # The Animator's state machines, clip evaluation, events and root motion, headless (no managed runtime).
  add_executable(radical_animator_test tests/animation/animator_test.cpp)
  target_link_libraries(radical_animator_test PRIVATE radical_runtime)
  target_compile_options(radical_animator_test PRIVATE -Wall -Wextra)
  target_link_options(radical_animator_test PRIVATE -static)
  add_test(NAME animator COMMAND radical_animator_test WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  # Crunch decoder against untrusted input. MinGW ships no libasan/libubsan, so UBSan runs in trap mode and
  # _GLIBCXX_ASSERTIONS bounds-checks std::vector/std::array; any out-of-range access or bad shift aborts the test.
  add_executable(radical_crunch_fuzz_test tests/render/crunch_fuzz_test.cpp runtime/render/crunch.cpp)
  target_include_directories(radical_crunch_fuzz_test PRIVATE runtime)
  target_compile_definitions(radical_crunch_fuzz_test PRIVATE _GLIBCXX_ASSERTIONS)
  target_compile_options(radical_crunch_fuzz_test PRIVATE -Wall -Wextra -fsanitize=undefined -fsanitize-trap=undefined
                         -fno-sanitize-recover=all)
  target_link_options(radical_crunch_fuzz_test PRIVATE -static)
  add_test(NAME crunch_fuzz COMMAND radical_crunch_fuzz_test)
  add_executable(radical_bc_decode_test tests/render/bc_decode_test.cpp runtime/render/bc_decode.cpp)
  target_include_directories(radical_bc_decode_test PRIVATE runtime)
  target_compile_options(radical_bc_decode_test PRIVATE -Wall -Wextra)
  target_link_options(radical_bc_decode_test PRIVATE -static)
  add_test(NAME bc_decode COMMAND radical_bc_decode_test)
  add_executable(radical_texture_mips_test tests/render/texture_mips_test.cpp)
  target_link_libraries(radical_texture_mips_test PRIVATE radical_runtime)
  target_compile_options(radical_texture_mips_test PRIVATE -Wall -Wextra)
  target_link_options(radical_texture_mips_test PRIVATE -static)
  add_test(NAME texture_mips COMMAND radical_texture_mips_test)
  # SystemInfo.GetGraphicsFormat(DefaultFormat) for the project's colour space, gamma and linear.
  add_executable(radical_default_format_test tests/render/default_format_test.cpp runtime/render/formats.cpp
                 runtime/render/crunch.cpp)
  target_include_directories(radical_default_format_test PRIVATE runtime)
  target_compile_options(radical_default_format_test PRIVATE -Wall -Wextra)
  target_link_options(radical_default_format_test PRIVATE -static)
  add_test(NAME default_format COMMAND radical_default_format_test)
  # Physics2D: polygon decomposition alone, then the world against the whole engine with no managed runtime loaded.
  add_executable(radical_physics2d_geometry_test tests/physics2d/geometry_test.cpp runtime/physics2d/geometry.cpp)
  target_include_directories(radical_physics2d_geometry_test PRIVATE runtime)
  target_compile_options(radical_physics2d_geometry_test PRIVATE -Wall -Wextra)
  target_link_options(radical_physics2d_geometry_test PRIVATE -static)
  add_test(NAME physics2d_geometry COMMAND radical_physics2d_geometry_test)
  add_executable(radical_physics2d_test tests/physics2d/physics2d_test.cpp)
  target_link_libraries(radical_physics2d_test PRIVATE radical_runtime)
  target_compile_options(radical_physics2d_test PRIVATE -Wall -Wextra)
  target_link_options(radical_physics2d_test PRIVATE -static)
  add_test(NAME physics2d COMMAND radical_physics2d_test WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  add_executable(radical_particles_test tests/particles/particles_test.cpp)
  target_link_libraries(radical_particles_test PRIVATE radical_runtime)
  target_compile_options(radical_particles_test PRIVATE -Wall -Wextra)
  target_link_options(radical_particles_test PRIVATE -static)
  add_test(NAME particles COMMAND radical_particles_test WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  # Unity behaviour contracts that games' parity work depends on (each one broke silently once): the tracks of a
  # playing director, uGUI's hierarchy messages, unsupported paths logging once, and the invokers dn2cpp emits for
  # the methods Unity's native side calls. `ctest -L contract` runs just these.
  # byval_dispatch: the engine's by-value dispatch never picks a by-ref overload.
  set(radical_contract_tests timeline_contract ugui_messages log_once byval_dispatch)
  add_executable(radical_byval_dispatch_test tests/scripting/byval_dispatch_test.cpp)
  add_executable(radical_timeline_contract_test tests/player/timeline_contract_test.cpp)
  add_executable(radical_ugui_messages_test tests/render/ugui_messages_test.cpp)
  add_executable(radical_log_once_test tests/core/log_once_test.cpp)
  foreach(t IN LISTS radical_contract_tests)
    target_link_libraries(radical_${t}_test PRIVATE radical_runtime)
    target_compile_options(radical_${t}_test PRIVATE -Wall -Wextra)
    target_link_options(radical_${t}_test PRIVATE -static)
    add_test(NAME ${t} COMMAND radical_${t}_test WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  endforeach()
  # The test-only seams (tests/common/test_seams.h): linked into these tests, never into radical.
  foreach(t ugui_messages log_once)
    target_sources(radical_${t}_test PRIVATE tests/common/test_seams.cpp)
    target_include_directories(radical_${t}_test PRIVATE tests/common)
  endforeach()
  # Transpiles a synthetic fixture with tools/dn2cpp-radical (trim on and off, with and without a preserve list) and
  # reads the method tables; skipped (77) without csc, the dn2cpp checkout or .NET 11.
  find_program(RADICAL_TEST_PYTHON NAMES python3 python)
  if(RADICAL_TEST_PYTHON)
    add_test(NAME native_invokers COMMAND ${RADICAL_TEST_PYTHON} -I ${CMAKE_SOURCE_DIR}/tests/dn2cpp/native_invokers_test.py
             --work ${CMAKE_BINARY_DIR}/native-invokers)
    set_tests_properties(native_invokers PROPERTIES SKIP_RETURN_CODE 77)
    list(APPEND radical_contract_tests native_invokers)
  endif()
  set_tests_properties(${radical_contract_tests} PROPERTIES LABELS contract)
  # No test or helper shows a window: every PC executable except the engine (radical) sets RADICAL_WINDOW=hidden
  # before main, overriding the caller's environment, and ctest passes it too.
  get_property(radical_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
  foreach(t IN LISTS radical_targets)
    if(NOT t STREQUAL "radical")
      get_target_property(t_type ${t} TYPE)
      if(t_type STREQUAL "EXECUTABLE")
        target_sources(${t} PRIVATE tests/common/hidden_window.cpp)
      endif()
    endif()
  endforeach()
  get_property(radical_tests DIRECTORY PROPERTY TESTS)
  set_tests_properties(${radical_tests} PROPERTIES ENVIRONMENT "RADICAL_WINDOW=hidden")
  # The notices of the libraries compiled in travel with the binary.
  configure_file(${CMAKE_SOURCE_DIR}/THIRD_PARTY_NOTICES ${CMAKE_BINARY_DIR}/THIRD_PARTY_NOTICES COPYONLY)
elseif(VITA AND RADICAL_VITA_GAME)
  # A game on the Vita: its dn2cpp output, the dn2cpp runtime and Boehm (runtime/dn2cpp), and the engine, in one VPK.
  include(hosts/vita/game.cmake)
elseif(VITA)
  # The Vita host (vitasdk's toolchain file sets VITA): engine probes through the GXM backend.
  include(hosts/vita/vita.cmake)
endif()

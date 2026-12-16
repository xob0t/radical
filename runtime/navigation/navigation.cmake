# Paths and serialized agent settings are available even in players without a navigation world.
target_sources(radical_runtime PRIVATE runtime/navigation/bindings.cpp runtime/navigation/agent.cpp
  runtime/navigation/obstacle.cpp runtime/bindings/navmesh_agent.cpp)
if(RADICAL_NAVMESH)
  radical_fetch_declare(recastnavigation
    GIT_REPOSITORY https://github.com/recastnavigation/recastnavigation.git
    GIT_TAG 6dc1667f580357e8a2154c28b7867bea7e8ad3a7  # v1.6.0, zlib
    SOURCE_SUBDIR no-cmake)
  FetchContent_MakeAvailable(recastnavigation)
  set(detour_dir "${recastnavigation_SOURCE_DIR}/Detour")
  add_library(radical_detour STATIC)
  foreach(src Alloc Assert Common NavMesh NavMeshQuery Node)
    target_sources(radical_detour PRIVATE "${detour_dir}/Source/Detour${src}.cpp")
  endforeach()
  set(crowd_dir "${recastnavigation_SOURCE_DIR}/DetourCrowd")
  target_sources(radical_detour PRIVATE "${crowd_dir}/Source/DetourLocalBoundary.cpp")
  target_include_directories(radical_detour PUBLIC "${detour_dir}/Include" "${crowd_dir}/Include")
  target_compile_definitions(radical_detour PUBLIC DT_VIRTUAL_QUERYFILTER)
  target_compile_definitions(radical_runtime PUBLIC RADICAL_NAVMESH)
  target_link_libraries(radical_runtime PUBLIC radical_detour)
  target_sources(radical_runtime PRIVATE
    runtime/navigation/tiles.cpp runtime/navigation/navmesh.cpp runtime/navigation/load.cpp
    runtime/navigation/movement.cpp runtime/navigation/carve.cpp runtime/navigation/avoidance.cpp)
endif()

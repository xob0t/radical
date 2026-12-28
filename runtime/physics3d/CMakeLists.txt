cmake_minimum_required(VERSION 3.20)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  project(radical_physics3d CXX)
  enable_testing()
endif()

include(FetchContent)
find_package(Git REQUIRED)
# The upstream repo includes large prebuilt SDKs and demos. Fetch just the CPU sources and headers.
set(px_commit a2c0428acab643e60618c681b501e86f7fd558cc) # PhysX 4.1.2
FetchContent_Declare(physx_sdk
  DOWNLOAD_COMMAND
    "${GIT_EXECUTABLE}" init <SOURCE_DIR>
    COMMAND "${GIT_EXECUTABLE}" -C <SOURCE_DIR> config remote.origin.url https://github.com/NVIDIAGameWorks/PhysX.git
    COMMAND "${GIT_EXECUTABLE}" -C <SOURCE_DIR> fetch --depth=1 --filter=blob:none origin ${px_commit}
    COMMAND "${GIT_EXECUTABLE}" -C <SOURCE_DIR> sparse-checkout set --cone physx/source physx/include pxshared/include
    COMMAND "${GIT_EXECUTABLE}" -C <SOURCE_DIR> checkout --detach ${px_commit}
)
FetchContent_MakeAvailable(physx_sdk)

set(PHYSX_ROOT_DIR "${physx_sdk_SOURCE_DIR}/physx")
set(PXSHARED_PATH "${physx_sdk_SOURCE_DIR}/pxshared")
set(PROJECT_CMAKE_FILES_DIR source/compiler/cmake)
set(PX_GENERATE_STATIC_LIBRARIES ON)
set(TARGET_BUILD_PLATFORM linux)
if(MINGW)
  set(CMAKE_CL_64 1)
  set(TARGET_BUILD_PLATFORM windows)
  set(RESOURCE_LIBPATH_SUFFIX x64)
endif()

# Use the SDK's component lists without its top-level build (MSVC flags, output directories,
# install layout, GPU binaries and generated files in the source tree).
set(px_targets PhysXFoundation LowLevel LowLevelAABB LowLevelDynamics PhysX PhysXCommon
    PhysXExtensions SceneQuery SimulationController PhysXTask PhysXCharacterKinematic PhysXCooking)
foreach(lib IN LISTS px_targets)
  include("${PHYSX_ROOT_DIR}/${PROJECT_CMAKE_FILES_DIR}/${lib}.cmake")
  set_target_properties(${lib} PROPERTIES CXX_STANDARD 11 CXX_EXTENSIONS ON POSITION_INDEPENDENT_CODE OFF)
  target_compile_options(${lib} PRIVATE -fno-strict-aliasing -fno-rtti -fno-exceptions -ffunction-sections -fdata-sections -Wno-invalid-offsetof)
  get_target_property(src ${lib} SOURCES)
  if(lib STREQUAL PhysXExtensions)
    # Body inertia, controller overlaps and the D6 constraint used by CharacterJoint.
    list(FILTER src INCLUDE REGEX "/Ext(RigidBodyExt|TriangleMeshExt|Joint|D6Joint)\\.cpp$")
  elseif(MINGW)
    list(FILTER src EXCLUDE REGEX "\\.rc$|/(NpWindows|WindowsCooking)DelayLoadHook\\.cpp$")
  endif()
  set_property(TARGET ${lib} PROPERTY SOURCES "${src}")
endforeach()
# These static CPU components have no dependency on the visual debugger or dynamic GPU loader.
foreach(lib PhysX PhysXExtensions)
  get_target_property(libs ${lib} INTERFACE_LINK_LIBRARIES)
  list(REMOVE_ITEM libs dl PhysXPvdSDK "$<LINK_ONLY:PhysXPvdSDK>")
  set_property(TARGET ${lib} PROPERTY INTERFACE_LINK_LIBRARIES "${libs}")
endforeach()
add_compile_definitions(PX_PHYSX_STATIC_LIB NDEBUG DISABLE_CUDA_PHYSX PX_SUPPORT_PVD=0)
target_sources(PhysX PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/px_shape_pose.cpp")
include_directories(SYSTEM "${PHYSX_ROOT_DIR}/include" "${PXSHARED_PATH}/include")

include(platform.cmake)

if(NOT TARGET radical_det_math)
  add_library(radical_det_math STATIC "${CMAKE_CURRENT_SOURCE_DIR}/../core/det_math.cpp")
  target_include_directories(radical_det_math PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/..")
  target_compile_options(radical_det_math PRIVATE -Wall -Wextra -ffp-contract=off)
endif()

add_library(radical_physics3d STATIC scene.cpp)
target_compile_features(radical_physics3d PUBLIC cxx_std_17)
target_include_directories(radical_physics3d PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/..")
target_link_libraries(radical_physics3d PRIVATE radical_det_math PhysXCharacterKinematic PhysXExtensions PhysXCooking)
if(NOT WIN32 AND NOT RADICAL_SWITCH)
  target_link_libraries(radical_physics3d PRIVATE pthread)
endif()
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR OR
   (VITA AND NOT RADICAL_VITA_GAME AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../tests/physics3d/scene_test.cpp"))
  add_executable(radical_physics3d_test ../../tests/physics3d/scene_test.cpp)
  target_link_libraries(radical_physics3d_test PRIVATE radical_physics3d)
  if(VITA)
    target_link_options(radical_physics3d_test PRIVATE -Wl,-q,--gc-sections)
    if(RADICAL_VITA_LTO)
      target_link_options(radical_physics3d_test PRIVATE -flto=auto)
    endif()
  else()
    add_test(NAME physics3d COMMAND radical_physics3d_test)
  endif()
endif()

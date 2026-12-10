# Physics2D (runtime/physics2d): Unity's 2D physics over Box2D. Included from the root CMakeLists.txt after
# radical_runtime is defined, for every host (PC and the Vita).

include(FetchContent)
# Box2D v2.4.2 (MIT), the engine Unity's classic Physics2D is built on. Its release tag, pinned by commit, not
# vendored; fetched with git as the other libraries are (runtime/render/render.cmake). Only its sources are built:
# its own CMake project isn't configured.
FetchContent_Declare(box2d
  GIT_REPOSITORY https://github.com/erincatto/box2d.git
  GIT_TAG 411acc32eb6d4f2e96fc70ddbdf01fe5f9b16230  # v2.4.2
  SOURCE_SUBDIR no-cmake  # no such folder: nothing of the repository's own build is configured
)
FetchContent_MakeAvailable(box2d)
set(RADICAL_BOX2D_SOURCES)
foreach(f
    collision/b2_broad_phase collision/b2_chain_shape collision/b2_circle_shape collision/b2_collide_circle
    collision/b2_collide_edge collision/b2_collide_polygon collision/b2_collision collision/b2_distance
    collision/b2_dynamic_tree collision/b2_edge_shape collision/b2_polygon_shape collision/b2_time_of_impact
    common/b2_block_allocator common/b2_draw common/b2_math common/b2_settings common/b2_stack_allocator
    common/b2_timer
    dynamics/b2_body dynamics/b2_chain_circle_contact dynamics/b2_chain_polygon_contact dynamics/b2_circle_contact
    dynamics/b2_contact dynamics/b2_contact_manager dynamics/b2_contact_solver dynamics/b2_distance_joint
    dynamics/b2_edge_circle_contact dynamics/b2_edge_polygon_contact dynamics/b2_fixture dynamics/b2_friction_joint
    dynamics/b2_gear_joint dynamics/b2_island dynamics/b2_joint dynamics/b2_motor_joint dynamics/b2_mouse_joint
    dynamics/b2_polygon_circle_contact dynamics/b2_polygon_contact dynamics/b2_prismatic_joint
    dynamics/b2_pulley_joint dynamics/b2_revolute_joint dynamics/b2_weld_joint dynamics/b2_wheel_joint
    dynamics/b2_world_callbacks
    rope/b2_rope)
  list(APPEND RADICAL_BOX2D_SOURCES ${box2d_SOURCE_DIR}/src/${f}.cpp)
endforeach()
# Unity's CollisionDetectionMode2D: a contact gets a time-of-impact pass only when one of its two bodies is Continuous
# (a Box2D bullet), whatever the bodies' types. Box2D also runs it for every dynamic body against static and kinematic
# ones, so a Discrete body stopped at a wall a step before Unity's contact. b2World::SolveTOI's pair test is changed
# in a copy of b2_world.cpp made at configure time (the fetched sources stay as they are); the build fails if Box2D's
# code no longer matches.
file(READ ${box2d_SOURCE_DIR}/src/dynamics/b2_world.cpp RADICAL_B2_WORLD)
foreach(side A B)
  set(from "bool collide${side} = b${side}->IsBullet() || type${side} != b2_dynamicBody;")
  string(FIND "${RADICAL_B2_WORLD}" "${from}" at)
  if(at EQUAL -1)
    message(FATAL_ERROR "Box2D's b2World::SolveTOI pair test changed: update runtime/physics2d/physics2d.cmake")
  endif()
  # Radical: Unity's rule, time of impact only for a pair with a Continuous (bullet) body.
  string(REPLACE "${from}" "bool collide${side} = b${side}->IsBullet();" RADICAL_B2_WORLD "${RADICAL_B2_WORLD}")
endforeach()
set(RADICAL_B2_WORLD_COPY ${CMAKE_CURRENT_BINARY_DIR}/radical-box2d/b2_world.cpp)
set(old "")
if(EXISTS ${RADICAL_B2_WORLD_COPY})
  file(READ ${RADICAL_B2_WORLD_COPY} old)
endif()
if(NOT old STREQUAL RADICAL_B2_WORLD)
  file(WRITE ${RADICAL_B2_WORLD_COPY} "${RADICAL_B2_WORLD}")
endif()
list(APPEND RADICAL_BOX2D_SOURCES ${RADICAL_B2_WORLD_COPY})
add_library(radical_box2d STATIC ${RADICAL_BOX2D_SOURCES})
target_include_directories(radical_box2d SYSTEM PUBLIC ${box2d_SOURCE_DIR}/include)
target_include_directories(radical_box2d PRIVATE ${box2d_SOURCE_DIR}/src ${box2d_SOURCE_DIR}/src/dynamics)
# Release asserts off (b2Assert is assert): the colliders Radical builds are checked before Box2D sees them
# (physics2d/geometry.h).
target_compile_definitions(radical_box2d PRIVATE NDEBUG)
target_link_libraries(radical_runtime PUBLIC radical_box2d)

target_sources(radical_runtime PRIVATE
  runtime/physics2d/geometry.cpp
  runtime/physics2d/world.cpp
  runtime/physics2d/query.cpp
  runtime/physics2d/load.cpp
  runtime/physics2d/animated.cpp
  runtime/bindings/physics2d.cpp
)

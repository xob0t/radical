# The Animator: clip and controller loading, state machines, evaluation into the scene, animation events, root
# motion, and the Animator/AnimationClip icalls. Included from the root CMakeLists.txt after radical_runtime, the
# assets and the render module.

target_sources(radical_runtime PRIVATE
  runtime/animation/load.cpp
  runtime/animation/humanoid.cpp
  runtime/animation/legacy.cpp
  runtime/bindings/legacy_animation.cpp
  runtime/animation/animator.cpp
  runtime/animation/animator_binding.cpp
  runtime/animation/animator_state_machine.cpp
  runtime/animation/animator_timeline.cpp
  runtime/animation/properties.cpp
  runtime/animation/timeline.cpp
  runtime/bindings/animation.cpp
)

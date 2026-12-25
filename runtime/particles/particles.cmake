# ParticleSystem (runtime/particles): Unity's particle system simulated on the CPU, drawn through the renderer's
# transient-draw path. Included from the root CMakeLists.txt after radical_runtime is defined, for every host.
target_sources(radical_runtime PRIVATE
  runtime/particles/animated.cpp
  runtime/particles/curves.cpp
  runtime/particles/simulate.cpp
  runtime/particles/render.cpp
  runtime/particles/load.cpp
  runtime/bindings/particles.cpp
)

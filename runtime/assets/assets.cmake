# Loaded scenes and assets, Resources, PlayerPrefs, settings from globalgamemanagers, and the
# --probe test mode. Included from the root CMakeLists.txt after radical_runtime is defined.

target_sources(radical_runtime PRIVATE
  runtime/assets/assets.cpp
  runtime/assets/asset_objects.cpp
  runtime/assets/managed_fields.cpp
  runtime/assets/scene.cpp
  runtime/assets/settings.cpp
  runtime/bindings/resources.cpp
  runtime/bindings/prefs.cpp
  runtime/player/probe.cpp
  runtime/player/probe_texture_pack.cpp
  runtime/player/probe_wrappers.cpp
)
target_link_libraries(radical_runtime PUBLIC radical_serialize)

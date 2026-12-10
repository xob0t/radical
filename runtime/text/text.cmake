# Legacy text (runtime/text): Font assets' font files read and their glyphs rasterized, TextGenerator's layout, and
# their icalls. Included from the root CMakeLists.txt after radical_runtime is defined, for every host.
target_sources(radical_runtime PRIVATE
  runtime/text/sfnt.cpp
  runtime/text/raster.cpp
  runtime/text/layout.cpp
  runtime/text/font.cpp
  runtime/bindings/text.cpp
)

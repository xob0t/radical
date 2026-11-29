// Shader lookup by name (Shader.Find).
#pragma once

#include <string>

namespace radical::render {

class Shader;

// A loaded shader with this name, or one from any open file (the game's, then Unity's
// built-in resources), loaded on first use. Null if there is none.
Shader* find_shader(const std::string& name);

}  // namespace radical::render

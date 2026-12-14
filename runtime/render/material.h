// Shader lookup by name (Shader.Find).
#pragma once

#include <string>

namespace radical::render {

class Material;
class Shader;

// A loaded shader with this name, or one from any open file (the game's, then Unity's
// built-in resources), loaded on first use. Null if there is none.
Shader* find_shader(const std::string& name);

// True when two live Materials are provably equivalent for drawing: same Shader, render_queue,
// exact keyword sequence, and bit-identical PropertySheet entries (keys, types, values, textures,
// and texture STs). Uses cached Material::compute_crc() for O(1) fast rejection before exact
// comparison, never trusting a hash alone.
bool materials_draw_equivalent(const Material* a, const Material* b);

}  // namespace radical::render

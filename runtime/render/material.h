// Shader lookup by name (Shader.Find).
#pragma once

#include <cstdint>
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

// Returns a canonical non-zero draw-equivalence ID for a live Material (0 if null/destroyed),
// cached on the Material across frames until its shader, render_queue, keywords, or PropertySheet
// version changes. Two live Materials return the same non-zero ID iff materials_draw_equivalent(a, b).
uint32_t material_draw_equiv_id(const Material* m);

}  // namespace radical::render

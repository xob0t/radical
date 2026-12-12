// What a run drew: one row per renderer and material, with the frames it was drawn in. For a port's effect coverage
// (which of a scene's materials, shaders and particle systems its routes and benches reached) without trace code in
// the game. Off by default; when off, the draw loop's call is one load and a branch.
//
//   RADICAL_DRAW_LOG=1        <run>/draw-log.tsv, beside frames.tsv
//   RADICAL_DRAW_LOG=<file>   that file (relative to the directory the run was launched from)
//
// A renderer counts as drawn in a frame when a camera's culled, sorted scene list holds it (render/sprite.cpp,
// draw_scene_list): sprites, meshes, particle systems, tilemaps, sprite shapes, lines, trails, and screen-space
// canvases as one row each (their own material column is "-"). Each of the renderer's materials is a row of its own.
// The file is written at the end of the run (player::run's shutdown, after Application.Quit too):
//
//   kind  object  material  shader  scene  first  last  frames  ranges
//
// `object` is the renderer's GameObject name, `scene` the active scene when it was first drawn, `frames` the number of
// frames it was drawn in, `ranges` those frames as first-last runs ("120-480,900-911"; a gap of a frame or more starts
// a new run). Names have tabs and newlines replaced by spaces. Rows are in first-drawn order.
#pragma once

#include <string>

namespace radical {
class Object;
}

namespace radical::render::draw_log {

extern bool g_on;

// Reads RADICAL_DRAW_LOG; `run_dir` is where frames.tsv goes. Call once, before the frame loop.
void init(const std::string& run_dir);
// A camera drew `obj` (a Renderer, or a Canvas when `canvas`) this frame. `kind` names the draw list's kind.
void note(const char* kind, const Object* obj, bool canvas, int frame);
// Writes the file.
void shutdown();

}  // namespace radical::render::draw_log

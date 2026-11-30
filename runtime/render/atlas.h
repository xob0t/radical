// Repacked atlases: a game's big texture atlases served from small pages made at build time
// (tools/vita-pack, docs/atlas.md). The scheme and its data are the T2D Vita port's
// (t2d-no-fate-vita, docs/textures.md, MIT); the port changes the game's code, this doesn't.
//
// T2D decodes twelve 4096x4096 PNG atlases ("packs") with ImageConversion.LoadImage at start and
// draws every sprite from them with baked quads whose UVs pick a frame's rect. 768 MiB as RGBA32 is
// three times the PS Vita's memory, and every scene draws from all twelve packs. The build step
// repacks every frame rect into 1024x1024 pages (and power-of-two pages for frames too big for one),
// grouped by the scenes that draw them, and writes a manifest: for every rect of every pack, its page
// and place.
//
// The game's code is not changed. At run time:
//   - LoadImage on bytes that are one of the manifest's packs (size and CRC-32) decodes nothing: the
//     Texture2D becomes the pack's stand-in, 4096x4096 with no pixels (adopt).
//   - A mesh draw whose main texture is a stand-in is moved to the page (redirect): the rect holding
//     the mesh's UVs is looked up, and the draw uses a copy of the mesh with its UVs moved into the
//     page, and the page as its texture. A copy is made once per mesh and kept. Every page side
//     divides the pack's, so UVs outside 0..1 (T2D's flipped meshes sample at uv - 1) wrap onto the
//     same texels with Repeat, as in the pack.
//   - Pages load at their first draw and stay while they fit a byte budget; past it, the least
//     recently drawn pages go first, except those bound in the camera queue being drawn.
//   - A mesh draw whose UVs lie in no single rect (or whose mesh isn't readable) gets the shader's
//     default texture, and is logged once per pack with its UV bounds. In T2D the only such draw is
//     BitmapData.fillRect: a quad with UVs 0..1 drawn with ColorTransformShader at _Color 0, whose
//     output is _Coloff whatever it samples, and which draws with whatever texture the material
//     held last. RADICAL_ATLAS_STRICT=1 makes such draws decode the pack instead, to check that.
//   - Anything else that reaches a stand-in's texels (another texture slot, GL, Blit, or an
//     unmapped draw under RADICAL_ATLAS_STRICT) decodes the pack itself, as the game would have,
//     and logs it once per pack (materialize).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace radical::render {
class Texture;
class Texture2D;
class Mesh;
}

namespace radical::render::atlas {

// Opens a manifest folder (atlas.bin and its pNNN.bin pages). budget_bytes counts pages at their
// size in the manifest (RGBA 4444: 2 bytes a texel), so the figure means the same on PC, where
// pages are expanded to RGBA8 for D3D11. 0: no limit. False, with the reason logged, if the
// manifest can't be read.
bool open(const std::string& dir, size_t budget_bytes);
bool active();

// ImageConversion.LoadImage: true if `data` is one of the packs, after making `t` its stand-in.
bool adopt(Texture2D* t, const uint8_t* data, size_t size, bool mark_non_readable);

// A draw of `mesh` with `tex` as its main texture. If tex is a stand-in, sets the mesh to draw
// instead and the page (null: the shader's default texture, for a mesh that maps into no rect)
// and returns true; false (under RADICAL_ATLAS_STRICT, for an unmapped mesh) leaves the stand-in.
bool redirect(Texture* tex, Mesh* mesh, Mesh*& out_mesh, Texture*& out_page);

// A stand-in reached other than through redirect: decodes its pack into it (Texture2D::gpu).
void materialize(Texture2D* t);

// Around a camera's queue (renderer.cpp): pages bound in it aren't evicted until it is drawn.
void queue_begin();
void queue_end();

// A mesh going away: its page copies go too.
void forget_mesh(const Mesh* m);

// The stats line for a window of frames (player/stats), and the run's totals at the end.
void log_window(int first, int last);
void log_run_end();

// The manifest, for the draw check.
struct AtlasRect {
    int x, y, w, h;  // in the pack, y from the bottom
    int page;
};
int pack_count();
bool pages_rgba4444();
int pack_size(int pack);
int rect_count(int pack);
AtlasRect rect(int pack, int i);

// The draw check (atlas_check.cpp, `radical --probe atlas`): every rect of every pack (the first
// pack_limit packs if > 0) that fits a target x target render texture, drawn as a T2D frame quad, from the pack decoded as the game decodes it
// and from its pages, in each variant, and the two read back and compared (with the pack's texels
// rounded to 4 bits per channel first when the pages are RGBA 4444).
struct CheckResult {
    int pack = 0;
    const char* variant = "";
    int rects = 0, skipped = 0;
    long long pixels_drawn = 0, pixels_differing = 0;
    int max_channel_difference = 0;
    bool failed = false;
};
std::vector<CheckResult> check_draws(int pack_limit, int target = 4096);

}  // namespace radical::render::atlas

// Texture packs: a game port's replacement for big source textures, served by the engine without
// changing the game's code (docs/texture-pack.md).
//
// A game port's build step cuts the frames a game draws out of its big source textures (atlases it
// decodes with ImageConversion.LoadImage) and packs them into small pages, then writes a manifest
// (render/texture_pack_manifest.h): each source by the SHA-256 and size of its encoded bytes, where
// each of its frames went, and each page's file and SHA-256. At run time:
//   - LoadImage on bytes that are one of the sources decodes nothing. The texture becomes the
//     source's stand-in: its size and metadata as LoadImage would set them, no pixels (adopt).
//   - A mesh draw whose main texture is a stand-in goes to the page holding the frame its UVs lie in,
//     with a copy of the mesh whose UVs are moved into the page (map). It does only when the draw is
//     equivalent: the pass samples _MainTex at the mesh's UVs (checked on the pass, render/renderer),
//     the sampler's wrap mode reaches the same texels, and the stand-in has no mips.
//   - A draw that maps into no single frame draws without the stand-in's texels only if its pass is
//     shown not to read them (renderer: a texture-independence check); otherwise the stand-in decodes
//     its source, as the game would have (materialize). So does anything else that reaches a
//     stand-in's texels: another texture slot, GL, Blit, a pass whose UVs aren't the mesh's.
//   - Pages are read, checked against their SHA-256 and uploaded at their first draw, and evicted
//     least recently drawn first to stay within a budget of device bytes, counting frees the GPU
//     hasn't finished with. Only pages a pending draw needs are pinned. A page that is missing or
//     damaged is never used: its draws fall back to the source texture and the source mesh.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "gfx/device.h"
#include "render/texture_pack_manifest.h"

namespace radical::render {
class Texture;
class Texture2D;
class Mesh;
}

namespace radical::render::texture_pack {

// Opens a manifest; its pages are files in the same folder. budget_bytes caps the device bytes the
// pages hold (0: no cap). False, with the reason logged, if the manifest isn't usable. A pack
// already open is closed first.
bool open(const std::string& manifest_path, size_t budget_bytes);
void close();
bool active();
// RADICAL_TEXTURE_PACK_STRICT=1: no texture-independence shortcut; an unmapped draw decodes its source.
bool strict();

// Where a source's encoded bytes can be read again (for materialize): sets data and size, using
// storage if it has to read them. Null: adopt looks for a persistent TextAsset holding the bytes.
using Reread = std::function<bool(std::vector<uint8_t>& storage, const uint8_t*& data, size_t& size)>;

// ImageConversion.LoadImage: true if `data` is one of the sources, after making `t` its stand-in.
// False (t untouched) for other bytes, and for a source with no way to read it again.
bool adopt(Texture2D* t, const uint8_t* data, size_t size, bool mark_non_readable, Reread reread = nullptr);
bool is_stand_in(const Texture* t);
// The stand-in's source decoded into it; from then on an ordinary texture.
void materialize(Texture2D* t);
void stand_in_gone(Texture2D* t);

// A mesh draw from a stand-in, moved to a page.
struct Mapping {
    std::shared_ptr<Mesh> mesh;  // the copy with page UVs; the draw holds it
    int page = -1;
};
enum class MapResult {
    Mapped,
    NoFrame,      // its UVs lie in no single frame
    Unsupported,  // the sampler, the stand-in's mips or the mesh's data rule it out
};
// submesh < 0: every submesh.
MapResult map(Texture2D* stand_in, Mesh* mesh, int submesh, const gfx::Sampler& sampler, Mapping& out);
const char* map_result_name(MapResult r);

// A page's device texture, loaded if needed and pinned until release(). Null if the page can't be
// used (missing, damaged, no device): the draw then falls back.
gfx::Texture* acquire(int page);
void release(int page);

// A mesh going away: its copies go too (draws holding one keep it until they are done).
void forget_mesh(const Mesh* m);

// Counters the renderer reports into, for the stats lines.
enum class Outcome { Redirected, Independent, DecodedNoFrame, DecodedPass, DecodedUnsupported, DecodedPage, Count };
void count(Outcome o, Texture2D* stand_in);
void count_check(bool independent_check);

size_t resident_bytes();
// The figures so far, for the probes.
struct Snapshot {
    size_t resident = 0, in_flight = 0, peak = 0;
    uint64_t loads = 0, evictions = 0, over_budget = 0, copies = 0;
    int pinned = 0;
    uint64_t outcomes[int(Outcome::Count)] = {};
};
Snapshot snapshot();
void log_window(int first, int last);
void log_run_end();

// For the draw check (texture_pack_check.cpp) and the stage tool.
const Manifest& manifest();
bool pages_rgba4444();

// The draw check (`radical --probe texture-pack`, and the Vita probe's step): every frame of every
// source (the first source_limit if > 0) that fits a target x target render texture, drawn as a
// quad from the source decoded as the game decodes it and from the stand-in (so from its page), in
// each variant, the two read back and compared. A source whose bytes the game's data doesn't hold
// gives a failed result. With RGBA 4444 pages the source's texels are rounded the same way first.
struct CheckResult {
    int source = 0;
    std::string variant;
    int frames = 0, skipped = 0;
    long long pixels_drawn = 0, pixels_differing = 0;
    int max_channel_difference = 0;
    bool failed = false;
    std::string why;  // when failed
};
// shader: the shader to draw with ("" for Hidden/BlitCopy); it must sample _MainTex at the UVs.
std::vector<CheckResult> check_draws(int source_limit, int target, const std::string& shader);

}  // namespace radical::render::texture_pack

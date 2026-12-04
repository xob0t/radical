// Texture substitution (docs/texture-subst.md): a game port's pack of device-ready texels for the game's serialized
// Texture2D assets. A listed texture is read from the pack instead of its .resS range or inline image data, so a staged
// copy of the data needs none of those bytes. The stored size, format and mips are the port's; the logical size
// (Texture.width and height, sprite rects, UVs) stays the asset's, and shaders see the stored size in _TexelSize
// (Texture2D::sampled_size).
#pragma once

#include <string>

#include "serialize/asset_db.h"

namespace radical::render {
class Texture2D;
}

namespace radical::render::texture_subst {

// Opens the pack: `explicit_path` (an option or RADICAL_TEXTURE_SUBST) if given ("none": no pack), else the data
// folder's own <data>/radical-textures/manifest.bin if it has one. The manifest is checked whole and its containers
// (regular files beside it, of the manifest's sizes) are held open until the end of the run. False, with the reason
// logged, only when a pack that was asked for, or that the data folder has, doesn't open: data staged without its
// textures' bytes can't run without it.
bool open_for_data(const std::string& data_dir, const std::string& explicit_path);

enum class Load {
    NotListed,  // no pack, or the pack doesn't list it: read the asset's own data
    Loaded,     // the texture holds the stored texels
    Failed,     // listed, but the asset isn't the one the pack was made from, or its bytes failed their checks
};

// For Texture2D::load_source: the stored texels of the asset `h` (a Texture2D, already read as `asset`) into `tex`:
// its pixels, format, mips and stored size. The asset must be the one the pack was made from (name, size, format, mips,
// and its stream range or inline size; an inline one may have none of its image bytes, which a stager cut out). The
// stored bytes' SHA-256 is checked and LZ4 decodes to exactly the texels' bytes. Failed leaves `tex` as it was.
Load load(Texture2D& tex, serialize::ObjectHandle h, const serialize::unity::Texture2D& asset);

// The run's figures, logged at the end of the run (player/stats.cpp).
void log_run_end();

}  // namespace radical::render::texture_subst

# Texture substitution

A game's own `Texture2D` assets are often far bigger than the PS Vita can hold: 4096² and 8192² atlases, RGBA32 sheets, Crunch or BC7 that GXM can't sample. A **texture substitution pack** lets a game port replace any of them, whole, with texels made for the device. The game's code and data are untouched: when Radical loads a texture the pack lists, it reads the pack instead of the asset's `.resS` range or inline image data.

This is not the [texture pack](texture-pack.md). That one cuts frames out of images the game decodes at run time (`ImageConversion.LoadImage`) and is frozen. Substitution covers serialized `Texture2D` assets only, one asset to one stored texture, with no draw-time logic.

## What the port gives the engine

A folder with `manifest.bin` and the containers it names (`runtime/render/texture_subst_manifest.h` has the byte layout; `tools/texture-subst/subst.py` writes and reads it). The manifest names the game build it was made from and, for each texture, keyed by **(asset file name, path ID)**:

- what the asset says: `m_Name` (whole), width and height, `TextureFormat`, mip count, complete image size, whether it is a readable one the port approved, and where its texels are (the stream file, offset and size, or the inline image data's size). The engine checks all of these against the asset it loaded, so a pack made from another build of the game is refused texture by texture (logged, and the asset's own data is read). It also holds the SHA-256 of the asset's own texel bytes ("Binding to the data", below).
- what is stored: a format GXM samples as it is (DXT1, DXT1 with one-bit alpha, DXT5, RGBA 4444, RGBA8, A8 for an Alpha8 asset, R8 for an R8 asset), sides of 1 to 4096 (powers of two of at least 4 for DXT, whose top level D3D11 makes only of whole blocks; a texture whose sides aren't powers of two has one mip), a mip chain, the codec (none, or one LZ4 block that decodes to exactly the chain's bytes), its range in a container, and the SHA-256 of the stored bytes.

The containers are plain files beside the manifest. Like the texture pack's, each is exactly its textures' ranges, with no gaps or overlaps, so every byte is covered by one SHA-256. They are opened once through the same checked folder reader (`render/texture_pack_file.h`: no links or reparse points, type and size checked on the open handle). That reader is the only piece shared with the texture pack. Its manifest format (sources by XXH3-128, frames, pages, passes, groups) has nothing a whole-texture substitution needs.

## What the engine does

- **Opening.** `--texture-subst <manifest>` on PC, `texture_subst <file>` in the Vita's `radical-game.txt`, or `RADICAL_TEXTURE_SUBST` on both. Without one, the data folder's own `<data>/radical-textures/manifest.bin` is opened when it is there, so a stager only has to put the pack in the data folder. `none` turns it off. A pack that was asked for, or that the data folder carries or requires, and doesn't open stops the run. The manifest is parsed whole and refused on any damage (`texture_subst::parse`; `tests/core/texture_subst_manifest_test.cpp`).
- **Loading.** `Texture2D::load_source` asks the pack first. For a listed texture it reads the stored range, checks its SHA-256, decodes LZ4, and keeps the texels with their format, stored size and mips. They are uploaded as they are (or from the first mip that fits a smaller device), then dropped from the CPU. A device without RGBA 4444 (D3D11) gets it expanded to RGBA8 at load; a block texture a device can't make is decoded to RGBA8 once at upload.
- **Sizes.** `Texture.width` and `height`, sprite rects and UVs stay the asset's **logical** size. Shaders get the stored size in `_TexelSize` (`Texture2D::sampled_size`, as for a texture read from a smaller mip), taken from the manifest before the texels are read, so the first draw has it too. A stored texture with a different aspect is fine: UVs are normalized.
- **Readable textures are substituted only when the port approves them.** Stored texels aren't the asset's pixels, and a readable texture's pixels are the game's to read and write (`GetPixels`, `SetPixels`). The engine refuses a listed asset whose `m_IsReadable` is set and reads its own data, unless the manifest marks that texture **approved readable** (its `kApprovedReadable` flag). That flag is the port's word that the game never reads or writes the texture's pixels on the CPU: most readable flags are import settings nobody needed, and only the port can audit its game's code for the reads. An approved texture becomes not readable when its stored texels are used, as if it had been imported without Read/Write: `isReadable` is false (asking loads it first, so the answer doesn't change later), and `GetPixels`, `GetPixels32` and `GetRawTextureData` throw Unity's `UnityException` ("Texture '...' is not readable"). A game that checks `isReadable` before it reads takes the non-readable path. A substitution the engine refuses (its bytes fail a check) leaves the texture readable, with its own data and CPU copy. The flag must match the asset: a texture marked approved whose asset isn't readable is refused as another build's. A port's builder leaves every other readable texture out. A `LoadImage` or `Reinitialize` replaces a texture's contents and ends any load of its asset still pending.
- **Figures.** The end of the run logs how many textures came from the pack (and how many of them were approved readable ones), the bytes read and decoded, the time spent reading, hashing and decoding, and whether the pack was bound to the data (`radical.log`, `texture-subst`).

## Binding to the data

The asset fields above catch another build's asset, but not one whose pixels changed and nothing else (a patch that redraws an atlas in place). So the pack is bound to the data it was made from, one of two ways:

- **Data a stager slimmed.** A stager that leaves the game's bytes out writes `<data>/radical-textures.required`: the manifest's SHA-256 in hex. The engine then requires that very pack: a missing pack, another manifest, or `none` stops the run at start-up, and nothing is substituted. The stager vouches for the rest: it checks the game's files against what the pack's builder recorded before it stages them.
- **A full install.** Without the marker, the engine reads each listed asset's own texel bytes the first time it loads it and checks their SHA-256 against the manifest's. A texture that doesn't match is refused and read from its own data. That costs one read of the original bytes per texture, on data that has them.

## Staging without the game's bytes

`AssetDatabase` opens a `.resS` or `.resource` file only the first time something reads a range of it. A stream file whose every reference is a texture the pack lists, with that very range, is never opened, so the stager leaves it out (and writes the marker above). `subst.skippable_streams(manifest, inventory)` lists them from `subst.inventory(data_dir)`, which records every streamed range of every class that streams; references are grouped by file name without letter case, as the engine opens them. Without the pack, those textures have no data, which is why such data requires it.

A listed texture whose texels are inline (in the serialized file, not a stream) can't be left out by leaving a file out. A stager may cut them instead: a copy of the serialized file where that `Texture2D`'s image data is 0 bytes long, every other object's bytes as they were. In data bound to the pack (the marker above), the engine takes an inline asset with 0 bytes of image data as the one the pack was made from; every other field is still checked. Without the marker it is refused, since its own texels can't be checked.

## Tools

`python -I -B tools/texture-subst/subst.py`:

- `<manifest> summary`, `verify` (every stored range read, its SHA-256 checked, LZ4 decoded to the exact size; prints each file's SHA-256), `sha256`;
- `inventory <Game_Data> [--json out.json]`.

As a library, a port's builder uses `Writer` (whose `add()` takes `approved_readable=True` for a readable asset the port approved, and refuses a readable one without it), `asset_info`, `encode` and `mip_chain` (DXT1/DXT5 by etcpak, DXT1 with one-bit alpha, RGBA 4444, A8, R8), `read_manifest`, `verify_pack`, `inventory`, `skippable_streams` and `REQUIRED_NAME`. What each texture becomes (size, format, mips) is the port's decision. Rubinite's rules are in `xob0t/rubinite-radical`, `tools/textures/`.

The `texture_subst` entry in `tools/api.json` is the format and the tool's interface (2).

# Optional Shader.Find catalog

A port can ship `radical-shaders.bin` in its Unity data folder to keep shared asset files closed when
`Shader.Find` asks for a name absent from the game. The Cg manifest describes available programs and
cannot answer this question.

## Generate after staging

Finish all data rewrites first, including scene cuts and asset compaction. Build the PC dump tool and
generate schemas for the Unity versions present, including the built-in resources. Then run

```sh
cmake --build build --target radical-dump
python -I tools/shader_catalog.py <final-data> --schemas work/typetrees -o <final-data>/radical-shaders.bin
```

Use `--dump <path>` for another build directory. For read-only PC data, write the output under `work/`
and set `RADICAL_SHADER_CATALOG` to its absolute path for the run. Omit the file on scan failure.
Include the finished catalog in the port's normal staged file inventory before computing the stage digest.

Use `--vita` for a deployment that preserves the staged files' UTC modification timestamps at the
precision reported by `sceIoGetstat`. A copy that rounds or resets them causes full discovery. Check the
open file counts in the `asset_index` memory log on the target. Regenerate after changing or replacing
any serialized files. The check assumes a stationary pack with reliable filesystem metadata. It cannot
detect an in-place rewrite that preserves every recorded field. Keep the port's usual content verification.

## Coverage and lookup

The generator starts at `globalgamemanagers`, every root `*.assets` and numbered `level` file, and both
`Resources/unity default resources` and `Resources/unity_builtin_extra` when present. Scenes can add
external references even though the shader index skips the scenes themselves. The generator follows
externals transitively with the loader's path rules. `radical-dump --file <name> --shader-names` uses
the player's typed Shader binding. An unresolved dependency, uncertain shader layout, unreadable or
empty name, partial scan or observed change during generation fails the build of the catalog.

The player still searches live shaders, open files and common resources first. On a miss it can skip
shared discovery only for a name absent from a complete, matching catalog. It checks the file records,
root asset listing and all currently open serialized files again on each such miss. A data overlay,
unknown file, invalid catalog or failed check leaves the ordinary search in place. A later hit still
discovers files in the original order, including for duplicate names.

## RSC1 format

The maximum size is 1 MiB. Integers are little-endian and strings are NUL-terminated UTF-8.

- Four magic bytes `RSC1`, then two u32 counts for files and unique names.
- One record per file in path order, with the data-relative path, u64 byte size and two u64 timestamps.
  On PC these are Unix nanoseconds for modification and creation (Windows) or status change (Linux).
  On Vita they are the decimal UTC date and time `YYYYMMDDhhmmss` as one integer and the microsecond field.
- Distinct shader names in strictly increasing UTF-8 byte order, case-sensitive.
- A u32 CRC32 over all preceding bytes.

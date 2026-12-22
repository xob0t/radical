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

The same file works on PC and Vita. Copies, FTP transfers and VPK installs can reset timestamps freely.
For an A/B run with the catalog installed, set `RADICAL_SHADER_CATALOG=0` or `none` for the control
and leave it unset to enable the catalog. Look for `accepted shader catalog` in the log and compare
the open file counts in the `asset_index` memory log. A rejected catalog logs the reason once.

Regenerate after changing any serialized file. The runtime verifies the Unity build using the CRC32
of the already open `globalgamemanagers` and checks the file inventory and sizes. It cannot detect a
same-size edit to another file that leaves `globalgamemanagers` unchanged. Keep the port's usual
pack content verification and leave the deployed data stationary during play.

## Coverage and lookup

The generator starts at `globalgamemanagers`, every root `*.assets` and numbered `level` file, and both
`Resources/unity default resources` and `Resources/unity_builtin_extra` when present. Scenes can add
external references even though the shader index skips the scenes themselves. The generator follows
externals transitively with the loader's path rules. `radical-dump --file <name> --shader-names` uses
the player's typed Shader binding and skips successfully decoded empty names just like the player.
An unresolved dependency, uncertain shader layout, unreadable name, partial scan or observed change
during generation fails the build of the catalog.

The player still searches live shaders, open files and common resources first. On a miss it can skip
shared discovery only for a name absent from a complete, matching catalog. The first such lookup
checks the catalog and data directory once per asset database. Further misses use a binary search
and check the names of all open serialized files in memory, so a newly opened file outside the
catalog restores discovery of its externals. Windows and Linux also check for root directory changes
via file notifications. A data overlay, unknown file, invalid catalog or failed check leaves the
ordinary search in place. A later hit still discovers files in the original order, including for
duplicate names. After discovery the player releases the catalog.

## RSC2 format

The maximum size is 1 MiB. Integers are little-endian and strings are NUL-terminated UTF-8.

- Four magic bytes `RSC2`, two u32 counts for files and unique names, then the u32 CRC32 of
  `globalgamemanagers`.
- One record per file in path order, with the data-relative path and u64 byte size. File lookup
  folds ASCII case like the asset database.
- Distinct shader names in strictly increasing UTF-8 byte order, case-sensitive.
- A u32 CRC32 over all preceding bytes.

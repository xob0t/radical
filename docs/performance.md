# Performance on PC: meshes, draws, start-up

What T2D costs under Radical in memory, draw calls and CPU time, as input for the Vita budget, and what each change did to it. Numbers and descriptions only; the runs stay under `work/`.

Measured on 2026-11-29: x64, D3D11, deterministic (`RADICAL_FIXED_DT=1`), hidden window, null audio, T2D 6000.0.60f1 from Steam. Level runs are `coverage/run_levels.py` in xob0t/t2d-radical (14,400 frames of play unless noted; it was `tools/coverage/run_levels.py` here then). "main" is 16deda9 plus the stats commit, which only adds log lines. Its `coverage/compare_runs.py` compares two sets of runs: screenshots byte for byte, and the figures below.

How the figures are taken:

- **Heap bytes** come from the stats' own accounting (`core/heap_bytes.h`): every heap block the objects own, each counted with the process heap's 8-byte header and 16-byte granules (measured against private bytes with 200,000 blocks per size: within 2 to 7%). They're exact where private bytes aren't: private bytes move by about ±50 MiB between runs of the same build (the D3D11 driver's allocations).
- **Frame CPU** is the frame's own work in the level (median of the 300-frame windows' p50s, worst window's p99), from two interleaved rounds of each build on Desert Town and Cyberdyne HQ level 7 (7,200 frames of play). The PC is shared, so only interleaved runs are compared.
- **Start-up** is the median of five interleaved runs of 101 frames: when frames 0 and 100 end, counted from process creation.
- **Draws** are device draws per frame in the level, averaged over the windows, with the worst window's maximum in brackets.

## main

The same in every level, because T2D makes its meshes at start (Hospital shown):

| | main |
|---|---|
| Mesh objects | 154,094 |
| Their heap bytes | 138.76 MiB in 925,379 blocks: 944 bytes a mesh |
| Object tables | 14.11 MiB: 96 bytes an object |
| Device buffers at the end of a level | 816 vertex + 815 index (one pair per mesh drawn) |
| Process private bytes, peak in the level | 1,270.6 MiB |

A T2D mesh is four vertices (float3 positions, float3 normals from RecalculateNormals, float2 uv) and six indices: 128 bytes of vertices and 12 of 16-bit indices. main held 648 bytes of object, six heap blocks per mesh (the object, three channels, the submesh vector, 32-bit indices) and the tables' entries.

Per level:

| Level | Frame CPU p50 / p99 (ms) | DrawMesh calls = device draws |
|---|---|---|
| Desert Town (11) | 1.58–1.62 / 4.11–4.36 | 49.9 (64) |
| Hospital (3) | 1.72 / 5.47 | 167.4 (193) |
| Cyberdyne HQ level 7 (7) | 1.77–1.79 / 3.83–3.94 | 207.5 (252) |
| Future War 3 (10) | 1.70 / 3.64 | 121.3 (256) |

Start-up: frame 0 ends 710 ms after process creation, frame 100 at 2,927 ms.

## Compact meshes

`render/compact-meshes`. Vertex channels and submesh indices are interned, immutable blobs (only the channels set, in their own format, indices 16-bit when they fit), shared between meshes with the same bytes; device copies are made per blob on first draw in a shared geometry pool.

Of the 154,094 meshes' channels there are 39,990 distinct position arrays, 73,857 distinct uv arrays, one normals array and one index array: 114,081 blobs.

| | main | compact meshes |
|---|---|---|
| Mesh objects on the heap | 138.76 MiB, 925,379 blocks | 25.86 MiB, 154,094 blocks |
| Shared mesh data (blobs and their table) | | 9.57 MiB |
| Per mesh | 944 bytes | 241 bytes: a 176-byte object (72 of it the Object base) and 64 bytes of shared data on average |
| Device buffers at the end of a level | 816 vertex + 815 index | 2 vertex + 1 index (a pool page each, and the GL buffer) |
| Mesh data on the device | 0.11 MiB in per-mesh buffers | 0.04 MiB in a 2 MiB pool |
| Private bytes, peak in the level | 1,270.6 MiB | 1,164–1,186 MiB |
| Frame CPU p50 / p99, Desert Town | 1.58–1.62 / 4.11–4.36 ms | 1.37–1.42 / 3.70–3.77 ms |
| Frame CPU p50 / p99, Cyberdyne HQ 7 | 1.77–1.79 / 3.83–3.94 ms | 1.57–1.68 / 3.52–4.02 ms |
| Frame 0 / frame 100 end | 710 / 2,927 ms | 697 / 2,915 ms |

Draws are unchanged. A first version wrote pool spans with `UpdateSubresource` into default-usage buffers, which a driver may copy or wait on while the GPU reads the buffer, and it looked slower in one set of runs (not interleaved, so not conclusive). The pool now writes spans with `WRITE_NO_OVERWRITE` maps, which its rule (a span is reused only after a GPU fence says the draws that read it are done) makes safe; the figures above are of that version.

## Batching

`render/draw-batching`. Consecutive items of a camera's sorted queue merge into one draw when the device would get exactly the same state and the vertices can be moved to world space exactly (see the comment at "batching" in `runtime/render/renderer.cpp`). All four of T2D's vertex programs pass the DXBC check.

Device draws per frame in the level (14,400 frames of play; the later changes draw the same, so Desert Town and Cyberdyne HQ 7 are from the final build's runs):

| Level | main | batching | Batches per frame |
|---|---|---|---|
| Desert Town (11) | 49.9 (64) | 29.6 (41) | 7.9 |
| Hospital (3) | 167.4 (193) | 28.6 (34) | 6.3 |
| Cyberdyne HQ level 7 (7) | 207.5 (252) | 49.8 (71) | 31.0; about 33 batches merging 200 draws a frame at the level's busiest |
| Future War 3 (10) | 121.3 (256) | 39.7 (61) | 11.4 |

| | compact meshes | batching |
|---|---|---|
| Frame CPU p50 / p99, Desert Town | 1.37–1.42 / 3.70–3.77 ms | 1.36–1.57 / 3.65–3.82 ms |
| Frame CPU p50 / p99, Cyberdyne HQ 7 | 1.57–1.68 / 3.52–4.02 ms | 1.46–1.47 / 3.78–3.81 ms |
| Device memory for batches | | two ring buffers, 4 MiB vertex and 1 MiB index; the busiest level writes 28 KiB a frame into them |

Before the DXBC check, only matrices with power-of-two scales were moved to world space, and the Hospital went from 167 to 159 draws: most of its sprites are scaled by other factors (torch beams, fades, 398×24 fills). What still splits batches is mostly a change of texture (T2D draws from twelve atlases in depth order), then of shader.

## Object tables

`core/object-tables`. A CPU profile of menu frames (an external stack sampler at a 1 ms period on the main thread) put about 90% of a frame in the player loop's search for scripts and cameras, which walked every live object several times a frame. Each class now has its own list, and the tables are smaller.

| | batching | object tables |
|---|---|---|
| Object tables | 14.11 MiB: 96 bytes an object | 8.05 MiB: 55 bytes an object |
| Frame CPU p50 / p99, Desert Town | 1.36–1.57 / 3.65–3.82 ms | 0.33 / 2.72–2.78 ms |
| Frame CPU p50 / p99, Cyberdyne HQ 7 | 1.46–1.47 / 3.78–3.81 ms | 0.37–0.40 / 2.47–2.48 ms |
| Whole run p50, 101 frames of start-up and menu | 1.17 ms | 0.14 ms |
| Frame 0 / frame 100 end | 706 / 2,911 ms | 685 / 2,775 ms |

Over all 19 levels (14,400 frames of play), frame CPU p50 is 0.23 to 0.41 ms, against 1.52 to 1.82 ms on main.

## Start-up and LoadImage

`render/load-image`. The same sampler on start-up:

- **Frames 49 to 60** (160 to 275 ms each on main) are T2D's twelve `ImageConversion.LoadImage` calls on its 4096×4096 atlas PNGs, one a frame. On main about 75% of those frames was stb_image's inflate and Paeth filter and most of the rest copies: stb's buffer into a vector, then a flipped copy into the texture's zero-filled pixels. The 930 audio loads aren't in them, and the game's own code and GC were under 1% of their samples.
- **Frame 0** (about 700 ms) is mostly not ours in the profile: process and IL2CPP start-up, GameAssembly's file reads, device enumeration, the window and the D3D11 device (about a third of the samples have no Radical frame on the stack at all). Ours in it: one LoadImage, making the 154,000 meshes (blob interning, RecalculateNormals, bounds, the objects), loading resources and audio clips. The game's own code (samples ending in GameAssembly under UnityMain.Start) is about 9%.

PNGs now decode through Wuffs into one buffer, copied once (flipped) into memory that isn't zero-filled first; JPEG and any PNG Wuffs refuses still go through stb_image. Both decoders give byte-identical RGBA on all 13 of T2D's PNGs.

| | object tables | LoadImage |
|---|---|---|
| Frame 0 ends | 685 ms | 628 ms |
| Frame 100 ends | 2,775 ms | 1,815 ms |
| Frames over 50 ms, added up | 2,062 ms | 1,160 ms |
| A 101-frame run, process start to exit | 2,844 ms | 1,880 ms |

## All of it against main

All 19 levels (14,400 frames of play, a screenshot every 400 frames) and the level-1 input script (`t2d-level1-pause.txt`, a screenshot every 100 frames), main's build against the final one:

- screenshots: 1,406 of 1,406 byte-identical in the levels, 64 of 64 in the level-1 script;
- every run exits 0 with no managed exception, no icall stub and no warning or error line apart from the 38 known start-up ones;
- `--probe all`: 92 passed (64 before, plus the 28 `mesh` checks); the render probe: 14 passed, its five images byte-identical.

| | main | final |
|---|---|---|
| Frame CPU p50 in play, 19 levels | 1.52–1.82 ms | 0.23–0.41 ms |
| Frame CPU p99 in play, 19 levels | 3.41–9.28 ms | 1.73–5.39 ms |
| Device draws per frame, 19 levels | 33–208 (a DrawMesh each, plus the Blit) | 21–50 |
| Mesh heap | 138.76 MiB | 35.43 MiB |
| Object tables | 14.11 MiB | 8.05 MiB |
| Device buffers | one pair per mesh drawn (up to 1,350 + 1,349) | 3 vertex + 2 index |
| Frame 100 ends | 2,927 ms | 1,815 ms |

## What still dominates memory for the Vita

From the final build's mem line, the same in every level:

| | |
|---|---|
| Texture2D on the device | 769.4 MiB: the twelve 4096² RGBA32 atlases and one more. Needs the old port's frame-level repack before anything else matters |
| A LoadImage in progress | two to three image-sized buffers for a moment (64 MiB each for a 4096² atlas) on top of the textures, before this work and after it |
| GC heap | 32.5 MiB (used 20 to 23.5). Each Mesh also has a managed wrapper and a GC handle there |
| Mesh objects and data | 35.4 MiB: 25.9 MiB of 176-byte objects, 9.6 MiB of shared blobs |
| RenderTextures | 16.2 MiB |
| Object tables | 8.1 MiB |
| Device geometry | a 2 MiB pool (about 1,000 blobs uploaded) and 5 MiB of batch rings, which could be far smaller (28 KiB a frame at most) |

Of a Mesh object's 176 heap bytes, 72 are the Object base (a 32-byte std::string name, a GC handle, the managed class); a compact name alone would save about 24 bytes on each of the 155,000 objects.

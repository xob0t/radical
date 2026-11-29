# Performance on PC: meshes, draws, start-up

What T2D costs under Radical in memory, draw calls and CPU time, as input for the Vita budget, and what each change did to it. Numbers and descriptions only; the runs stay under `work/`.

Measured on 2026-11-29: x64, D3D11, deterministic (`RADICAL_FIXED_DT=1`), hidden window, null audio, T2D 6000.0.60f1 from Steam. Level runs are `tools/coverage/run_levels.py` (14,400 frames of play unless noted). "main" is 16deda9 plus the stats commit, which only adds log lines. `tools/coverage/compare_runs.py` compares two sets of runs: screenshots byte for byte, and the figures below.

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

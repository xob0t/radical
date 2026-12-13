# Performance on PC: how a game's cost is measured

What a game costs under Radical in memory, draw calls and CPU time, as input for the Vita budget, and how each engine change is judged. Numbers and descriptions only; the runs stay under `work/`. A game's own figures are in its port (T2D's: t2d-radical `docs/performance.md`, with the runs that judged the changes below).

Runs are x64, D3D11, deterministic (`RADICAL_FIXED_DT=1`), with a hidden window and null audio, on the run harness ([run-harness.md](run-harness.md)). A port's level runs and their comparison (screenshots byte for byte, and the figures below) are its own scripts.

How the figures are taken:

- **Heap bytes** come from the stats' own accounting (`core/heap_bytes.h`): every heap block the objects own, each counted with the process heap's 8-byte header and 16-byte granules (measured against private bytes with 200,000 blocks per size: within 2 to 7%). They're exact where private bytes aren't: private bytes move by about ±50 MiB between runs of the same build (the D3D11 driver's allocations). `I mem` logs a per-subsystem and per-class breakdown at the end of each run, and a `tables:` line for what the engine keeps beside the objects (the first-use list, `GameObject.Find`'s name index, the script and tick lists, the physics step caches, the particle seed counts, the open audio banks' header tables, the bus reverbs' delay lines) (and every 300 frames with `RADICAL_MEM_LOG=1`; otherwise periodic lines are an O(1) light summary).
- **Frame CPU** is the frame's own work in a level (median of the 300-frame windows' p50s, worst window's p99), from two interleaved rounds of each build. The PC is shared, so only interleaved runs are compared.
- **GPU & submit timings** (`RADICAL_GPU_PROFILE=1`): writes `gpu-profile.tsv` beside `frames.tsv` with D3D11 GPU timestamp queries and per-frame state/RT counters on PC (#224), or GXM CPU-submit stage/draw counters on PS Vita (#277). For [hardware scene timing](run-harness.md) on Vita use `RADICAL_GPU_PROFILE=gpu`. Use `gpu-split` to isolate passes in a separate diagnostic run.
- **Estimated Vita GPU time** (`RADICAL_GPU_COST=1`): writes `gpu-cost.tsv` beside `frames.tsv`, each frame's PS Vita GPU time estimated on PC from what it draws; the gate reports it for every route ([gpu-cost.md](gpu-cost.md)).
- **Start-up** is the median of five interleaved runs of 101 frames: when frames 0 and 100 end, counted from process creation.
- **Draws** are device draws per frame in a level, averaged over the windows, with the worst window's maximum in brackets.
- **CPU profiles** come from an external stack sampler at a 1 ms period on the main thread.

To measure what one engine cache or fast path saves, turn it off with its switch ([engine-switches.md](engine-switches.md)) and compare interleaved runs with and without it.

## The engine changes these figures judged

- **Compact meshes** (`render/compact-meshes`). Vertex channels and submesh indices are interned, immutable blobs (only the channels set, in their own format, indices 16-bit when they fit), shared between meshes with the same bytes; device copies are made per blob on first draw in a shared geometry pool. The pool writes spans with `WRITE_NO_OVERWRITE` maps, and a span is reused only after a GPU fence says the draws that read it are done. A first version wrote spans with `UpdateSubresource` into default-usage buffers, which a driver may copy or wait on while the GPU reads the buffer.
- **Batching** (`render/draw-batching`). Consecutive items of a camera's sorted queue merge into one draw when the device would get exactly the same state and the vertices can be moved to world space exactly (see `runtime/render/batching.cpp`). A vertex program qualifies through the DXBC check. Two ring buffers, 4 MiB of vertices and 1 MiB of indices, hold the batches. What splits batches is a change of texture, then of shader.
- **Object tables** (`core/object-tables`). The player loop's search for scripts and cameras walked every live object several times a frame. Each class now has its own list, and the tables are smaller.
- **LoadImage** (`render/load-image`). PNGs decode through Wuffs into one buffer, copied once (flipped) into memory that isn't zero-filled first; JPEG and any PNG Wuffs refuses still go through stb_image. Both decoders give byte-identical RGBA.

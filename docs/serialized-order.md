# Packing serialized objects in read order

A port can place small objects that load together next to one another in a staged Unity file. This can reduce
block-cache refills when a prefab's references jump between classes. The loader, object table order, IDs, type
indices and payloads stay the same. The pass is optional and applies to one loose, little-endian format-22 file
at a time. Players need no trace, order file or special build of the engine.

## Record once per build

Use a separate desktop recording build. The default build and Vita compile out the hook.

```sh
cmake -G Ninja -B build-record -DRADICAL_READ_ORDER_TRACE=ON
cmake --build build-record --target radical
RADICAL_WINDOW=hidden RADICAL_AUDIO=null RADICAL_FIXED_DT=1 \
  RADICAL_FIRST_USE="$list" RADICAL_READ_ORDER_TRACE="$absolute_trace" \
  build-record/radical.exe --game "$game" --game-assembly "$port_dll" \
  --schemas "$schemas" --work work/record --frames 1
```

Use the port's dn2cpp assembly and usual startup settings. The trace covers the main thread only. Each TSV row
gives kind, Unity frameCount (0 during startup, 1 during the first Update), file basename, absolute byte offset
and length. `range` records valid nonempty serialized reads before prefetch and the block cache, including hits.
`io` counts loader file requests **below** the cache, across all files, for comparison. These requests don't
measure physical device reads or elapsed time. Running with `RADICAL_FIRST_USE_TRACE` at the same time leaves
the file observer to that trace, so the order trace then contains only ranges.

## Make the order and pack a copy

```sh
python -I tools/serialized_order.py make "$data/resources.assets" --trace "$absolute_trace" \
  --first-use "$list" --scene "$startup" --scene "$menu" -o work/order.tsv
mkdir -p work/overlay
python -I tools/serialized_order.py pack "$staged/resources.assets" --order work/order.tsv \
  --expect-sha256 "$staged_input_sha256" -o work/overlay/resources.assets
```

* Give `make` the **exact file the trace read**, including any overlay. It maps each range wholly inside a
  payload to its object. A different layout can map the same offset to an unrelated object. Both commands accept
  an optional `--expect-sha256` for their own input file.
* Repeat `--trace` or `--first-use` in priority order, or supply only one kind of input. After all traces,
  `make` appends unseen `obj` entries from [first-use lists](first-use.md), in list order. Repeated `--scene`
  filters these entries without changing their order. The default includes every scene. Texel, variant and bank
  rows describe other work.
* The port can keep the resulting UTF-8 TSV or supply its own. Each row gives the exact file basename and signed
  decimal path ID, then optional class ID and serialized byte size. Blank checks are omitted. Lines starting
  with `#` are comments. The first matching entry wins. Missing IDs and mismatched checks are skipped.
  Both commands default to `--max-size 32768` bytes inclusive. Pass the same limit to both.
* Run `pack` **after** [scene cuts](scene-cuts.md) and [inline texture stripping](texture-subst.md). A cut object
  is absent, a changed size fails a recorded size check, and a zero-byte object has nothing to promote. Remaining
  payloads follow in original physical order. External streams and the stream descriptors inside objects stay
  untouched. The tool keeps the data offset and uses the largest power of two up to 16 bytes that divides
  every nonempty object's relative offset.
  It updates the relative starts and header file length for the new padding, reopens the copy and verifies the
  metadata and every raw payload before replacing the output. Use a separate output directory, never the install.

## Port staging and checks

Bind the order to the port's checked game build. Include the order digest, tool version, limit and staged input
digest in the port's build inputs. Compute final file sizes, hashes and the data stage marker **after** packing.
The generic web base exporter leaves game data transforms to the port. A Python browser builder can ship
`tools/serialized_order.py` and `tools/recovered/engine_classes.py` in that relative layout and call
`serialized_order.repack(name, staged_bytes, order_text.splitlines(), max_size=32768)` at the same point.
Check the returned bytes against the desktop plan's final size and SHA-256 before packaging. Keep original
game identity checks on the original files.

Run the same route with and without the packed file using [RADICAL_DATA_OVERLAY](run-harness.md), keeping any
other staged replacements identical. Compare frame hashes, screenshots and `io` rows from independent runs.
Check later scenes outside the training trace for stalls, read-ahead coverage and peak heap. Measure matched
builds on hardware before enabling the pass by default.

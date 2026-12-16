Unlimited `SpriteMask` custom sorting ranges and opaque depth interaction. An orthographic camera renders
into a 128x64 ARGB32 `RenderTexture` with a 24-bit depth-stencil buffer, sampling strip centres as `RRGGBB`.
`default` (`spritemask-ranges`): `disjoint_in` (8 disjoint custom ranges `(10*k, 10*k+5]` with per-strip
`VisibleInsideMask` colours), `disjoint_out` (same 8 masks with `VisibleOutsideMask` on the 8th range),
and `overlap_in` / `overlap_out` (6 simultaneously overlapping custom ranges `(k, 100+k]` at order 50 plus
an unmasked 7th strip). `opaque-depth` (`spritemask-opaque-depth`): an opaque `Unlit/Color` quad at `z = 2`
in front of a left-half `SpriteMask` at `z = 5` and behind a `VisibleInsideMask` sprite at `z = 1`, checking
whether the mask is depth-occluded by earlier opaque geometry.

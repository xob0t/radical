Negative-determinant world transform winding and `unity_WorldTransformParams.w`. An orthographic camera views four
quads across its quadrants: positive scale with `Cull Back`, `scale = (1, -1, 1)` with `Cull Back`, `scale = (1, -1, 1)`
with `Cull Front`, and a reverse-wound quad with `scale = (1, -1, 1)` and `Cull Front`. The shader encodes the sign of
`unity_WorldTransformParams.w` from both the vertex and fragment stages into RGB (`FF0000` for `+1`, `00FFFF` for `-1`,
`000000` when culled). `texture`: renders into a 64x64 RenderTexture. `screen`: renders to the screen and reads back in
`WaitForEndOfFrame`.

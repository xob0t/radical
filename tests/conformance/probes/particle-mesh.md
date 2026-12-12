ParticleSystemRenderer's Mesh render mode: two particles placed with `SetParticles` (sizes 2 and 1, at the emitter and
1 unit right of it) under an orthographic camera, baked with `BakeMesh(BakePosition | BakeRotationAndScale)`. `mesh`:
drawn as a quad mesh made in code, cropped to the billboard's top middle (vertices x -0.1..0.1, y 0..0.5; UVs u
0.4..0.6, v 0.5..1). `billboard`: the same particles as billboards. The baked vertex and index counts, and each vertex
with its UV, sorted so the order of particles doesn't matter

ParticleSystemRenderer Sprites-mode TextureSheetAnimation (untrimmed, tall, tight-cropped, and multi-sprite sheets),
`ParticleSystemRenderSpace.Velocity` alignment, and 3D particle rotations (`startRotation3D` and 3D
`RotationOverLifetime`), baked with `BakeMesh(BakePosition | BakeRotationAndScale)` under orthographic cameras.
`crop`: untrimmed 64x32 and tall 32x64 sprites, tight-cropped 32x16-in-160x64 sprites with centered pivot, off-center
sprite pivot `(0.25, 0.75)`, and renderer pivot `(0.5, -0.25, 0)`, plus 2-sprite sheets pairing full 160x64 and
tight-cropped 32x16-in-160x64 frames in both orders. `velocity`: `ParticleSystemRenderSpace.Velocity` across axis,
diagonal, 3D, and zero velocities without rotation and with `startRotation3D = (pi/2, pi/2, 0)`, under both identity
and 90-deg Y-rotated cameras, plus Mesh render mode. `rot3d`: 3D Euler start rotations `(30, 45, 60)` degrees under
World, Local (90 deg Z emitter), View (identity and rotated camera), and Mesh (World and View) modes, plus
`RotationOverLifetime` with `separateAxes`.

PhysicMaterial with inverted friction (`staticFriction=0.4 < dynamicFriction=2.0`) compared against matched `(2.0, 2.0)` and `(0.4, 0.4)` controls.

Three tilted dynamic boxes (`0.116 x 0.290 x 0.116`, `mass=1`, tilted 15 degrees so one corner contacts a `topY=0` static floor sharing the same material, `bounciness=0.5`, Average/Average combine) start with velocity `(1.50, 0, 0)` at 60 Hz, alongside three rotation-frozen flat boxes pushed from rest with `(10, 0, 0)` N (`0.4*g < 10 < 2.0*g`). Position, rotation and velocity are logged at fixed steps 1, 5, 10, 15 and 20.

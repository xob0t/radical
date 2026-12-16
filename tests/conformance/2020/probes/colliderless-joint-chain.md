Three-body CharacterJoint chain (`Leg -> Foot -> colliderless Toe`) resting with -10 mm initial penetration on a `y=6.0` floor at 60 Hz (`solverIterations=7`).

`Leg` is a dynamic capsule (`mass=3.5`). `Foot` (`mass=1.0`) carries an offset, rotated child `BoxCollider` (`size=(0.1162, 0.2904, 0.1162)`, `localPos=(0, 0.0989, -0.0298)`, `localRot=(-0.2766, 0, 0, 0.9610)`) and connects to `Leg` via a projected `CharacterJoint` (`low=5`, `high=45`, `swing1=10`, `swing2=10`). `Toe` is a colliderless `Rigidbody` (`mass=1.0`) connected to `Foot` via an all-locked `CharacterJoint` (`enableCollision=true`).

Logs `Foot` and `Toe` inertia tensor, inertia tensor rotation and center of mass at start, then records all three body poses for 15 fixed steps. Exact float tokens (`f:`) allow up to 2 ULPs for MSVC vs GCC rounding in PhysX's Jacobi inertia diagonalizer (the pose tokens `p:` remain strict).

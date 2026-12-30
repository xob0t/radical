# Physics3D scene backend

`runtime/physics3d/` implements a CPU 3D physics backend over [PhysX 4.1.2](https://github.com/NVIDIAGameWorks/PhysX/tree/a2c0428acab643e60618c681b501e86f7fd558cc) (BSD 3-Clause), gated by `-DRADICAL_PHYSICS3D=ON` (default `OFF`; enabled for PS Vita VPKs via `vita.physics3d` in `game-pack.json` or `build.py --vita-physics3d`, [game-pack.md](game-pack.md)).

## Build and test

```sh
# PC (use a separate build dir to keep default builds fast):
cmake -G Ninja -B work/physics3d -DRADICAL_PHYSICS3D=ON
cmake --build work/physics3d --target radical radical_physics3d_test radical_physics3d_player_test \
  radical_physics3d_queries_test radical_physics3d_rigidbody_test radical_physics3d_triggers_test \
  radical_physics3d_collisions_test -j2
ctest --test-dir work/physics3d -R '^physics3d' --output-on-failure

# Standalone VitaSDK cross-link check:
cmake -G Ninja -S runtime/physics3d -B work/physics3d-vita -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE="$VITASDK/share/vita.toolchain.cmake"
cmake --build work/physics3d-vita --target radical_physics3d_test -j5
```

For offline builds, point `FETCHCONTENT_SOURCE_DIR_PHYSX_SDK` at a local checkout of the pinned PhysX commit (`physx/include`, `physx/source`, `pxshared/include`). `runtime/physics3d/platform.cmake` patches MinGW (Win32 foundation, SSE2, COFF linkage) and VitaSDK (Unix/newlib/pthreads, no affinity/PI/FP-trap calls); threading uses Radical's own `WorkerPool` (`runtime/physics3d/worker_pool.h`) rather than PhysX's default CPU dispatcher.

## Player integration (`runtime/physics3d/world.cpp`)

Shares one PhysX scene across loaded levels, reading gravity, default material, contact offset, solver iterations, max depenetration velocity, max angular speed, sleep/bounce thresholds, and the 32×32 layer matrix from `PhysicsManager` in `globalgamemanagers`.

- **Lifecycle & removal order:** Supports scene/prefab loads, `AddComponent`, and `Instantiate`. `RemovalBatch::flush` releases pending joints before pending actors in disable/destroy order (falling back to creation order) so PhysX slot reuse stays deterministic across hash-table order. Empty scenes skip stepping.
- **Materials (`PhysicMaterial` / class 134):** Per-shape static/dynamic friction, bounciness, and combine modes (handling Unity 2020 vs Unity 6 combine-mode numbering and finite max-float friction). Fallback defaults: friction `0.6`, bounce `0`, combine `Average`. Runtime material mutation is unsupported.
- **Colliders:**
  - `BoxCollider`, `SphereCollider` (world radius = max abs lossy scale), `CapsuleCollider` (X/Y/Z axis, collapses to sphere when scaled height <= diameter).
  - `MeshCollider`: static nonconvex triangle mesh (requires CPU geometry; nonconvex triggers and Rigidbody-attached nonconvex meshes unsupported); convex PhysX hull shared across positive scales (reflection/shear baked per hull).
- **`CharacterController`:** Immediate upright capsule sweep (`Move`) writing world displacement back to Transform (`collisionFlags`, `isGrounded`, `velocity`). Queries see a separate 80%-scale kinematic proxy updated on the next physics step (matching Unity 6000.3). Resizing/teleporting recreates the controller; `SimpleMove` and hit callbacks are unsupported.
- **Sync & queries (`runtime/bindings/physics3d_queries.cpp`):** `FixedUpdate.PhysicsFixedUpdate`, `Physics.SyncTransforms`, and `CharacterController.Move` synchronize changed transforms/shapes. `Physics.autoSyncTransforms` (`m_AutoSyncTransforms`, default `false`) flushes dirty watched transforms before queries, Rigidbody pose reads, and Unity 2020 collider bounds/closest-point reads. Supports `Raycast`, `RaycastAll`, `SphereCast`, `SphereCastNonAlloc`, `CapsuleCast`, and `OverlapSphere` with `QueryTriggerInteraction` (`UseGlobal` follows `queriesHitTriggers`).
- **Triggers:** Post-step PhysX overlap pairs (at least one trigger + one Rigidbody/Controller, layers allowed, distinct actors) dispatch `OnTriggerEnter`/`Stay`/`Exit` to the trigger's GameObject/Rigidbody and solid's Rigidbody/GameObject (disabled scripts included).
- **`Rigidbody` & `ConstantForce` (`runtime/physics3d/rigidbody.cpp`):** Compound child shapes attach to nearest ancestor Rigidbody; supports mass, drag, gravity, `detectCollisions` (preserves COM/inertia and constraints), constraints (principal-axis rotation locks, world position locks), CCD (`Continuous`, `ContinuousDynamic`, `ContinuousSpeculative`), kinematic `MovePosition`/`MoveRotation`, `AddForce`/`AddRelativeForce`/`AddTorque`/`AddRelativeTorque`/`AddForceAtPosition`/`AddExplosionForce` (all 4 `ForceMode`s), `Sleep`/`WakeUp`, `ConstantForce` (class 75, runs once per `ScriptRunBehaviourFixedUpdate`), and `RigidbodyInterpolation.Interpolate` (NLERP/SLERP in `PreUpdate`; `Extrapolate` displays latest fixed pose).
- **Solid collisions:** Post-step dynamic pairs dispatch `OnCollisionEnter`/`Stay`/`Exit` with fresh Unity 2020 `Collision` payloads (pre-step relative velocity, summed impulse, `ContactPoint` positions/normals/separations/collider IDs; empty on Exit). `Physics.IgnoreCollision` / `GetIgnoreCollision` supported.
- **`CharacterJoint` (class 144, `character_joint.cpp`):** PhysX D6 locked-translation constraint with twist/swing limits, springs, projection tolerances, mass scales, automatic/manual anchors, and serialized path-ID submission order on scene load/Instantiate. Switching motion/CCD mode on a jointed body updates in place without reordering constraints.

## Scene contract & unsupported features

- **Scene API (`runtime/physics3d/scene.h`) & threading (`worker_pool.h`):** Main-thread API with multi-threaded `PxCpuDispatcher` stepping (`RADICAL_PHYSICS_WORKERS`: defaults to `1` Core-2 worker + cooperative main thread on Vita, max `2`; defaults to `0` inline on PC/Linux, max `8`). `RADICAL_PARALLEL_TRIGGERS` controls parallel trigger-pair evaluation and `RADICAL_BATCH_COMPOUND_MASS` controls batched compound-body mass updates. Positions in metres, positive dimensions, unit quaternions; 32-bit layer masks; `add` / `add_moving` / `add_controller` / `move_controller` / `step` / ray/sweep/overlap queries (`InitialOverlap::Include|Exclude`).
- **Not yet supported:** Runtime `PhysicMaterial` mutation, nonconvex triggers/dynamic meshes, primitive collider shear, `CharacterController.SimpleMove`/hit callbacks, `RigidbodyInterpolation.Extrapolate`, manual inertia tensors, joint break forces / force reporting / articulation bodies / other joint types, Unity 6 native Rigidbody/Joint binding ABIs (see [conformance.md](conformance.md)).
- **Unity 2020 offline probes:** `tests/physics3d/{DetectionProbe,ForceProbe,ContactVelocityProbe}.cs` run via Unity 2020.3 `-batchmode -nographics -noaudio -quit -executeMethod <Probe>.Run`.

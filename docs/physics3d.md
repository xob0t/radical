# Physics3D scene backend

[Scene](../runtime/physics3d/scene.h) is a single-threaded CPU physics backend. The
`RADICAL_PHYSICS3D` CMake option defaults to `OFF`. With it off, Radical skips the SDK download,
compilation and tests. With it on, the PC player connects Unity 2020 CharacterControllers,
BoxColliders, Rigidbodies and CharacterJoints to PhysX. The scene library and its test can also be built independently.

## Build and test

On the PC, use a separate build folder so ordinary builds keep their existing settings.

```sh
cmake -G Ninja -B work/physics3d -DRADICAL_PHYSICS3D=ON
cmake --build work/physics3d --target radical radical_physics3d_test radical_physics3d_player_test radical_physics3d_queries_test radical_physics3d_rigidbody_test -j2
ctest --test-dir work/physics3d -R '^physics3d' --output-on-failure
```

For a standalone build on a host without the rest of Radical's dependencies, add
`-S runtime/physics3d -DCMAKE_BUILD_TYPE=Release` to the configure command. For VitaSDK, cross-link
the same test as an ARM ELF.

```sh
cmake -G Ninja -S runtime/physics3d -B work/physics3d-vita -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE="$VITASDK/share/vita.toolchain.cmake"
cmake --build work/physics3d-vita --target radical_physics3d_test -j5
arm-vita-eabi-size work/physics3d-vita/radical_physics3d_test
```

The [build](../runtime/physics3d/CMakeLists.txt) fetches [PhysX 4.1.2](https://github.com/NVIDIAGameWorks/PhysX/tree/a2c0428acab643e60618c681b501e86f7fd558cc)
with Git sparse checkout. It builds static CPU libraries from source using the SDK's component
lists. For offline builds, set `FETCHCONTENT_SOURCE_DIR_PHYSX_SDK` to an absolute path to that
revision containing `physx/include`, `physx/source` and `pxshared/include`. Keep the SDK outside
tracked files. Include its [BSD 3-Clause notice](https://github.com/NVIDIAGameWorks/PhysX/blob/a2c0428acab643e60618c681b501e86f7fd558cc/LICENSE.md)
when distributing binaries that link PhysX.

The [platform edits](../runtime/physics3d/platform.cmake) generate build-local files. MinGW uses
the Win32 foundation with GCC alignment and SSE2 headers, COFF linkage for vector constants and
no MSVC debugger thread-naming exception. VitaSDK uses the Unix foundation with newlib and
pthreads, without Linux affinity syscalls, mutex priority inheritance or GNU floating-point trap
controls. Neither target starts a worker pool. The Vita test is a link check only. It does not
produce a VPK or establish device performance, stack usage or floating-point behaviour.

## PC player

The [player bridge](../runtime/physics3d/world.cpp) shares one scene across loaded levels. It
reads gravity and the 32 layer masks from `PhysicsManager` in `globalgamemanagers`. The
[Unity 2020 bindings](../runtime/bindings/physics3d.cpp) take managed receivers, including
on methods named `_Injected`. The components support scene and prefab loading,
`AddComponent` and `Instantiate`.

- `CharacterController.Move` immediately sweeps the upright capsule and writes the displacement
  back through the Transform in world space. The caller supplies gravity in the displacement.
  `collisionFlags` and `isGrounded` describe the last move. The centre uses the full Transform,
  height scales along Y, and radius scales by the larger absolute X or Z scale.
- `CapsuleCollider` uses its local X, Y or Z direction. Height includes both caps and scales
  along that axis. The larger absolute scale across the other two axes determines the radius.
  If the scaled height is at most the diameter, the resulting shape is a sphere. The centre
  follows the full Transform, including signed scale. Bounds and closest points use the same geometry.
- `FixedUpdate.PhysicsFixedUpdate` synchronizes transforms and steps PhysX. `Physics.SyncTransforms`
  and each move also synchronize, including changes to parents, dimensions, layers and the
  collision matrix. This scans live boxes, capsules, controllers and bodies on each sync. Moving a body
  updates its pose. Editing its physical properties or attached shapes rebuilds its actor. Inactive, disabled, prefab and retired objects stay out of
  collision, and trigger colliders never block motion.
- [Default scene queries](../runtime/bindings/physics3d_queries.cpp) support boolean and closest
  raycasts, closest sphere casts, `RaycastAll`, `SphereCastNonAlloc` and `OverlapSphere`
  against synchronized solid boxes and capsules. The first query can create
  the scene before a fixed step, even without a controller. Repeated casts reuse synchronized
  poses. Call `Physics.SyncTransforms` to publish edits between steps. Collider creation, retirement,
  layer changes and instance ID reassignment invalidate the query cache.
- Cast masks are independent of simulation layers. Casts skip initial overlaps and report
  each hit with its collider instance ID, point, normal and travel distance. Multi-hit results
  have unspecified order. Allocating queries return a typed empty array on a miss.
  The non-allocating sweep stops at capacity and leaves unused elements unchanged.
  The [query tests](../tests/physics3d/queries_test.cpp) exercise the Unity 2020 payload and masks.
- The [player test](../tests/physics3d/player_test.cpp) uses synthetic serialized files and
  calls the registered bindings, including floor, wall, layer and lifecycle cases. The Unity 6
  conformance player uses a different binding ABI.

### Rigidbody

The [Rigidbody bridge](../runtime/physics3d/rigidbody.cpp) attaches each enabled solid box or capsule
to the nearest Rigidbody on the same GameObject or an ancestor. Shapes without a body stay static.
An actor can carry multiple shapes with their own offsets, rotations, layers and collision masks.
A Rigidbody with no solid colliders or with `detectCollisions` off still moves.

- Dynamic actors use project gravity unless `useGravity` is off. The [direct bindings](../runtime/bindings/rigidbody.cpp)
  expose mass, damping, constraints, solver iterations, collision detection mode, pose and
  linear and angular velocity. Each fixed step writes world poses back to Transforms in parent-first
  order and updates velocities. Changes made directly to Transforms teleport the actors on sync.
- Kinematic actors follow Transform changes and accept `MovePosition` and `MoveRotation` targets
  for the next step. The [Rigidbody test](../tests/physics3d/rigidbody_test.cpp) exercises both
  motion types without a controller in the scene.
- `interpolation` is stored and returned. Rendering uses the latest fixed pose. Forces,
  manual inertia tensors and collision callbacks are outside this implementation. The player
  also lacks mesh colliders, shear, `SimpleMove`, trigger and controller queries and the `autoSyncTransforms` switch.

### CharacterJoint

The [component](../runtime/physics3d/character_joint.cpp) loads class 144 and resolves its
`m_ConnectedBody` reference. `Instantiate` remaps references inside the clone. The
[Unity 2020 bindings](../runtime/bindings/character_joint.cpp) support `Joint.connectedBody`,
anchors, automatic anchor configuration, axes, twist and swing limits and their springs,
collision and preprocessing. An explicit null body attaches to the world. A missing, inactive
or retired body suspends the constraint.

Each joint uses a PhysX D6 constraint with locked translation. The owner's local twist axis and
swing axis define X and Y. The connected frame preserves their relative orientation at first
sync. Positive owner spin reaches the low twist limit, as measured by the
[Unity probe](../tests/conformance/probes/character-joint.md). Manual anchors scale with each
Transform. Automatic anchors align at connection time. Replacing either actor after a mass,
collider or kinematic edit preserves the reference pose. Removing an actor releases its
constraints before the actor itself. Removing a joint releases it on the next sync.

Serialized projection tolerances and inverse mass scales also reach PhysX. D6 shares restitution
and contact distance across a limit pair or cone, so the bridge uses the larger of the two
values. When neither specifies a positive distance, PhysX computes its usual margin from
the range. A zero swing limit locks that axis. Break forces, force reporting, articulation bodies,
other joint types and Unity 6 joint bindings remain unsupported. The Unity 6 probe records the
reference behaviour with an expected difference. The [native tests](../tests/physics3d/rigidbody_test.cpp)
exercise the Unity 2020 calling convention.

## Scene contract

Create, use and destroy scenes on one thread. Live scenes share the SDK. Each scene owns its
actors and can be destroyed independently. Supply positions in metres, positive shape dimensions
and unit quaternions. `add` takes one centred box, sphere or Y-axis capsule. `add_moving`
takes a list of local shapes and returns a single body ID. Ray and sweep hits also carry the
hit shape's optional collider identifier. All shapes use a shared material (static and dynamic friction 0.6, zero restitution). Call `step` once per fixed interval.
It completes the simulation and fetches results before returning.

Each of the 32 layers has one bit. Both bodies' masks must admit the other layer for contact.
Raycasts, sweeps and overlaps select layers independently. A zero query mask selects nothing.
Raycasts and sweeps report the closest body, including initial overlaps by default.
Use `InitialOverlap::Exclude` to skip them. Overlap order is unspecified.
The [tests](../tests/physics3d/scene_test.cpp) exercise simultaneous scenes, removal, filtering,
rotated capsules and 128 bodies settling on a floor.

## Capsule controllers

Each scene creates its PhysXCharacterKinematic manager on first use. `add_controller` returns
a scene-local `ControllerId` or `no_controller` on failure. Call `remove_controller` to retire an
ID early. Destroying a scene releases all remaining controllers. A removed ID stays invalid.

```cpp
CapsuleController capsule;
capsule.position = {0, 2, 0};
auto id = scene->add_controller(capsule);
if (auto move = scene->move_controller(id, {0.1f, -0.05f, 0}, 1.0f / 60)) {
    // move->position is also available immediately from scene->controller_position(id).
    if (move->grounded()) { /* supported on this move */ }
}
```

- The upright Y capsule uses a world-space centre and total height including both caps.
  The radius and `skin_width` must be positive and the height must exceed the diameter.
  Skin maps to the PhysX contact offset. A vertical sweep onto a flat floor stops with the
  centre about `height / 2 + skin_width` above it.
- Supply a displacement in metres including any gravity and a positive elapsed time in seconds.
  Movement sweeps and slides immediately, independently of `step`. The optional nonnegative
  `min_distance` stops short sweep iterations (default 0.0001 m). Invalid inputs or IDs return
  an empty optional. The `Sides`, `Above` and `Below` bits can combine. `grounded()` reports
  `Below` for this move only. Include downward motion when testing for support.
- Both collision masks must accept the other layer, including between controllers. Later moves
  see earlier moves. Body queries exclude the SDK's smaller kinematic proxy, which can interact
  with dynamic bodies during `step` using the same masks.
- `step_offset` ranges from zero to the total height. PhysX uses constrained capsule climbing,
  so the result also depends on the contact angle and displacement. `slope_limit_degrees`
  ranges from 0 to 90 degrees from horizontal. Steeper faces on static boxes prevent climbing.
  At 90 the slope test is disabled. PhysX does not enforce that limit on dynamic actors,
  spheres or capsules.

Start clear of other shapes. There is no explicit controller depenetration pass, resizing,
teleport, or hit callback API. The player replaces a controller when it resizes or teleports.
Events, mesh cooking and other joint types are future work. There is no claim of
Unity parity or cross-platform bitwise determinism.

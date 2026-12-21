# Physics3D scene backend

[Scene](../runtime/physics3d/scene.h) is a single-threaded CPU physics backend. The
`RADICAL_PHYSICS3D` CMake option defaults to `OFF`. With it off, Radical skips the SDK download,
compilation and tests. With it on (and in PS Vita VPKs via `vita.physics3d` in `game-pack.json` or
`build.py --vita-physics3d`; see [game-pack.md](game-pack.md)), the player connects Unity 2020 CharacterControllers,
BoxColliders, SphereColliders, CapsuleColliders, MeshColliders, Rigidbodies, ConstantForces and CharacterJoints to PhysX. The scene library and its
test can also be built independently.

## Build and test

On the PC, use a separate build folder so ordinary builds keep their existing settings.

```sh
cmake -G Ninja -B work/physics3d -DRADICAL_PHYSICS3D=ON
cmake --build work/physics3d --target radical radical_physics3d_test radical_physics3d_player_test radical_physics3d_queries_test radical_physics3d_rigidbody_test radical_physics3d_triggers_test radical_physics3d_collisions_test -j2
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
controls. Neither target starts a worker pool. The standalone `radical_physics3d_test` ELF above is
only a cross-link check (it does not produce a VPK); full PS Vita game VPKs compile and link PhysX
into `radical_runtime` when `vita.physics3d` is set in `game-pack.json` or `build.py --vita-physics3d`
passes `-DRADICAL_PHYSICS3D=ON` ([game-pack.md](game-pack.md)).

## Player

The [player bridge](../runtime/physics3d/world.cpp) shares one scene across loaded levels. It
reads gravity, the default contact material and the 32 layer masks from `PhysicsManager` in `globalgamemanagers`. The
[Unity 2020 bindings](../runtime/bindings/physics3d.cpp) take managed receivers, including
on methods named `_Injected`. The components support scene and prefab loading,
`AddComponent` and `Instantiate`.

When a sync finds missing components, the bridge releases them in the order they were
first disabled or destroyed since the previous sync. Components without a lifecycle
notification fall back to creation order. PhysX reuses released slots on subsequent steps.
The [removal probe](../tests/conformance/probes/physics3d-removal.md) checks that creating
empty GameObjects cannot change later contacts through hash table order. A component
reactivated before sync keeps its existing actor if its geometry is unchanged.

Destroying a hierarchy retires children before their parent, in sibling order.
`RemovalBatch::flush` releases all pending joints (in recorded lifecycle order) before
pending actors so removing a shared body cannot retire attached joints in hash order,
including across `SetActive(false)` or separate destroys in the same step. The
[stack probe](../tests/conformance/2020/probes/release-stack.md) compares sibling groups
with parent-child pairs. Empty scenes skip the PhysX step, so released slots become
reusable only after a step with an actor present.

- Box, sphere, capsule and mesh colliders retain authored static and dynamic friction,
  bounciness and both combine modes from class 134 (`PhysicMaterial` in Unity 2020,
  `PhysicsMaterial` in Unity 6). Each shape on a compound body uses its collider's
  material. A missing reference inherits the project default. Without either material,
  friction is 0.6, restitution is zero and both combine modes are Average. Clones copy
  the authored values. Runtime material mutation is unsupported.
  Unity 2020 stores Minimum as 1 and Multiply as 2 in the unprefixed combine fields.
  Unity 6 reverses those numbers in its `m_` fields. The
  [material probe](../tests/conformance/probes/physics3d-material.md) also checks a
  high-grip surface with zero bounce. Unity 2020 stores positive infinity for its
  friction, while Unity 6 writes the largest finite float. Radical uses that finite
  value for PhysX and preserves the material's bounce and combine modes.
- `CharacterController.Move` immediately sweeps the upright capsule and writes the displacement
  back through the Transform in world space. The caller supplies gravity in the displacement.
  `collisionFlags` and `isGrounded` describe the last move. The controller's `velocity` is the
  actual world displacement after collision divided by the scaled step. At zero delta time
  Unity reports the displacement itself. Parent motion is excluded. The centre uses the full Transform,
  height scales along Y, and radius scales by the larger absolute X or Z scale.
- A static, nonconvex `MeshCollider` cooks the triangle submeshes of its shared mesh, including
  base vertex offsets. The full transform preserves mirrored faces and parent scale. The actor is
  reused until the transform, mesh revision or filtering changes. The player needs CPU geometry,
  even if script access is disabled. Nonconvex triggers and nonconvex meshes attached to a Rigidbody
  are unsupported.
- A convex `MeshCollider` uses the PhysX CPU hull of the shared mesh's vertex positions.
  Statics, compound Rigidbodies and triggers can share a hull across poses and positive scales.
  Reflection and shear are baked into the vertices. A new mesh revision or a different reflection
  or shear needs a new hull. Both mesh paths use the default cooking options and require CPU data.
  The [Unity probe](../tests/conformance/probes/physics3d-mesh.md) checks surface hits and gaps,
  signed scale, clones, removal, convexity changes and a moving kinematic parent.
- `SphereCollider` transforms its local centre with the full signed Transform. Its world radius
  uses the largest absolute axis of the lossy scale. Bounds, closest points, simulation and
  queries all use that radius.
- `CapsuleCollider` uses its local X, Y or Z direction. Height includes both caps and scales
  along that axis. The larger absolute scale across the other two axes determines the radius.
  If the scaled height is at most the diameter, the resulting shape is a sphere. The centre
  follows the full Transform, including signed scale. Bounds and closest points use the same geometry.
- `FixedUpdate.PhysicsFixedUpdate` synchronizes transforms and steps PhysX. `Physics.SyncTransforms`
  and each move also synchronize, including changes to parents, dimensions, layers and the
  collision matrix. This scans live meshes, boxes, spheres, capsules, controllers and bodies on each sync. Moving a body
  updates its pose. Editing its physical properties or attached shapes rebuilds its actor. Inactive, disabled, prefab and retired objects stay out of
  collision, and trigger colliders never block motion.
- [Automatic sync](../tests/conformance/probes/physics3d-auto-sync.md) follows
  `PhysicsManager.m_AutoSyncTransforms` and the runtime `Physics.autoSyncTransforms` setting.
  It defaults to false. When enabled, scene queries, Rigidbody pose reads and Unity 2020
  collider bounds and closest-point reads publish pending Transform edits, including
  edits made before enabling. A setting change alone leaves
  the edits pending. The player watches physics Transforms and their ancestors, so repeated
  queries with no relevant movement reuse the scene. Explicit sync and fixed steps still run
  independently of this setting.
- [Default scene queries](../runtime/bindings/physics3d_queries.cpp) support boolean and closest
  raycasts, closest sphere casts, `RaycastAll`, `SphereCastNonAlloc` and `OverlapSphere`
  against synchronized static triangle meshes, convex hulls, boxes, spheres, capsules and CharacterControllers. `QueryTriggerInteraction` selects triggers independently of
  solids. `UseGlobal` follows `Physics.queriesHitTriggers` (from PhysicsManager, default true).
  The first query can create
  the scene before a fixed step, even without a controller. Repeated casts reuse synchronized
  poses. With automatic sync off, call `Physics.SyncTransforms` to publish edits between steps. Collider creation, retirement,
  layer changes and instance ID reassignment invalidate the query cache.
- The [controller probe](../tests/conformance/unity/Assets/Conformance/Probes/Controller3DProbe.cs)
  measures a query capsule with 80% of the controller's world radius and height in Unity 6000.3.23f1.
  `Move` changes the Transform immediately. Queries keep seeing the previous position, even after
  `Physics.SyncTransforms`, until the next physics step. A separate kinematic body with a zero
  collision mask follows this timing. It reports the controller's collider ID and cannot block
  movement or send trigger messages. The SDK proxy remains excluded from queries.
- Cast masks are independent of simulation layers. Casts skip initial overlaps and report
  each hit with its collider instance ID, point, normal and travel distance. Multi-hit results
  have unspecified order. Allocating queries return a typed empty array on a miss.
  The non-allocating sweep stops at capacity and leaves unused elements unchanged.
  The [query tests](../tests/physics3d/queries_test.cpp) exercise the Unity 2020 payload and masks.
- The [player test](../tests/physics3d/player_test.cpp) uses synthetic serialized files and
  calls the registered bindings, including floor, wall, layer and lifecycle cases. The Unity 6
  conformance player uses a different binding ABI.

### Triggers

Trigger shapes participate in scene queries without affecting motion or mass properties.
After each successful fixed step and Rigidbody write-back, PhysX overlaps identify pairs with
at least one trigger and at least one Rigidbody or CharacterController. Both layers must permit
the pair. Shapes on one actor never notify one another. The controller uses its full upright capsule
at the end of movement. Crossing a trigger completely between steps can go undetected.

The first overlapping step sends `OnTriggerEnter` and `OnTriggerStay`. Further overlapping steps send
Stay, then separation sends `OnTriggerExit`. Disabling or destroying a collider drops its pairs silently.
Each message passes the other collider. The trigger's GameObject and its attached Rigidbody receive it,
once if they share a GameObject. A solid collider's Rigidbody receives it, or the collider's own
GameObject if there is no body. Disabled scripts on active GameObjects can receive these messages.

The [dispatch test](../tests/physics3d/triggers_test.cpp) covers callback-time removal, identity changes,
layers and controllers. The [Unity probe](../tests/conformance/unity/Assets/Conformance/Probes/Trigger3DProbe.cs)
checks fixed-step timing, compound routing and a sphere entering and leaving a trigger as its scale
changes. Its CTest uses the [conformance player](conformance.md) and skips when the player or its
default Radical build is missing.

### Rigidbody

The [Rigidbody bridge](../runtime/physics3d/rigidbody.cpp) attaches each enabled box, sphere, capsule or convex mesh
to the nearest Rigidbody on the same GameObject or an ancestor. Shapes without a body stay static.
An actor can carry multiple shapes with their own offsets, rotations, layers and collision masks.
Updating a layer or collision mask in place preserves the last two poses for interpolation. The
[interpolation probe](../tests/conformance/probes/physics3d-interpolation.md) changes the
layer between fixed steps and checks that the displayed motion continues smoothly.
A Rigidbody with no solid colliders still moves. Switching off `detectCollisions` hides the body's
shapes from queries, contacts and triggers immediately. The shapes still determine its centre of mass
and inertia, including when a kinematic chain switches to dynamic simulation. Toggling detection
preserves the actor and its constraints and leaves pending Transform edits unsynchronized.
The [joint probe](../tests/conformance/probes/physics3d-detection.md) checks two offset pendulums
with and without detection. The [Unity 2020 torque probe](../tests/physics3d/DetectionProbe.cs)
also checks an offset sphere before, during and after disabling detection. Run it like the force
probe below with `-executeMethod DetectionProbe.Run`.

- The [project defaults probe](../tests/conformance/probes/physics3d-defaults.md) checks when
  solid shapes make contact and how fast an overlap resolves. Shapes use
  `defaultContactOffset` from `PhysicsManager`. Character controllers keep their own `skinWidth`.
  New, loaded and cloned bodies inherit the project solver iteration counts,
  `defaultMaxDepenetrationVelocity`, `defaultMaxAngularSpeed` and `sleepThreshold`,
  and the scene applies `bounceThreshold`. Per-body overrides survive actor rebuilds.
  Missing settings retain the previous 0.02 shape offset, 2.0 bounce threshold, 6 position
  and 1 velocity iterations, 7 rad/s max angular speed, 0.005 sleep threshold and
  effectively unlimited separation speed.
- Dynamic actors use project gravity unless `useGravity` is off. The [direct bindings](../runtime/bindings/rigidbody.cpp)
  expose mass, damping, constraints, solver iterations, collision detection mode, pose,
  center of mass, inertia tensor and principal axes, and linear and angular velocity. Each
  fixed step writes world poses back to Transforms in parent-first order and updates velocities. Changes made directly to Transforms teleport the actors on sync.
- [Rotation locks](../tests/conformance/probes/physics3d-rotation-lock.md) zero the corresponding
  principal inverse moments of dynamic bodies. Those axes rotate with the body and can be tilted
  by child colliders. Position locks use world axes. Changing constraints projects existing spin
  onto the free principal axes. Unity 2020 masks explicit `angularVelocity` assignments in world
  space. Direct `AddTorque` in `Acceleration` or `VelocityChange` mode bypasses inertia, including
  rotation locks. Torque from a point force always uses inertia.
- The [continuous collision probe](../tests/conformance/probes/physics3d-ccd.md) checks fast
  spheres against thin boxes. `ContinuousDynamic` sweeps against static, dynamic and kinematic
  bodies, including discrete targets. `Continuous` sweeps against statics and bodies using
  `ContinuousDynamic` or `ContinuousSpeculative`. Kinematics use speculative detection for
  all non-discrete modes.
- Kinematic actors follow Transform changes and accept `MovePosition` and `MoveRotation` targets
  for the next step. The [Rigidbody test](../tests/physics3d/rigidbody_test.cpp) exercises both
  motion types without a controller in the scene.
- Dynamic actors accept `AddForce`, `AddRelativeForce`, `AddTorque`, `AddRelativeTorque` and
  `AddForceAtPosition` in all four Unity force modes. Relative inputs use the body's world
  rotation at the call. Point forces use the world centre of mass of the synchronized shapes.
  After editing existing collider dimensions or offsets, call `Physics.SyncTransforms` to publish
  the new inertia. PhysX resolves the velocity changes at the call, and integrates them once
  at the next fixed step, even across intervening syncs and mass changes.
- `IsSleeping` reflects automatic sleep after simulation and immediate `Sleep` and `WakeUp`
  requests. Sleep clears velocity and pending forces. A nonzero force or torque wakes the body.
- `ConstantForce` (class 75) submits forces once per `ScriptRunBehaviourFixedUpdate`, after
  negative-order scripts and before default-order scripts. It uses the dynamic Rigidbody on the
  same GameObject. `AddComponent` supplies a missing body even when the managed build cannot
  read `RequireComponent`. World and relative force and torque use `ForceMode.Force`. Relative vectors
  rotate with the body at submission, independent of scale. The setters just store vectors.
  Disabling the component stops future submissions. `Sleep` can still clear the current one.
  An early script that enables a component must wait until the next pass for its first submission.
  The [probe](../tests/conformance/unity/Assets/Conformance/Probes/ConstantForceProbe.cs)
  measures wake timing and velocity on a rotated box. Unity 2020.3.49f1 and 6000.3.23f1
  give the same results. The native test exercises the Unity 2020 bindings. Unity 6's native
  receiver signatures remain an expected difference in the conformance suite.
- `RigidbodyInterpolation.Interpolate` presents the last two simulation poses in PreUpdate.
  Small turns use normalized linear interpolation when the absolute quaternion dot product
  exceeds 0.95. Larger turns use spherical interpolation. FixedUpdate,
  Rigidbody pose getters and physics queries use the completed pose. `None` and the currently unsupported
  `Extrapolate` display the latest fixed pose. Explosion forces, other joints,
  and manual inertia tensors are outside this implementation. The player
  also lacks shear for primitive colliders and `SimpleMove`.

### Solid collisions

PhysX reports solid shape pairs after simulation. Both layers must allow the pair and at least
one Rigidbody must be dynamic. Each side sends messages to the attached Rigidbody's GameObject,
or to the collider's GameObject for a static shape. Disabled scripts can receive them.
The first step sends `OnCollisionEnter`, subsequent awake steps send `OnCollisionStay`, and
separation sends one `OnCollisionExit`. Removing or disabling a collider drops the pair silently.
Rebuilding an actor preserves the pair if its colliders and attached bodies still match.
CharacterController proxies do not generate these messages.

The [Unity 2020 binding](../runtime/bindings/physics3d.cpp) creates a fresh `Collision` for
each listening side. It carries the other collider and body. On Enter and Stay the relative
velocity is the other body's linear velocity minus the recipient's at the start of the step.
Queued forces and kinematic targets can change the resulting motion without changing that
value. Both recipients see the same summed impulse, oriented by the contact pair order.
`ContactPoint` records carry the world position, normal toward the recipient, separation
and both collider IDs. Exit has an empty array. The [synthetic test](../tests/physics3d/collisions_test.cpp)
checks this layout with actual PhysX contacts. The [Unity 6 probe](../tests/conformance/unity/Assets/Conformance/Probes/Collision3DProbe.cs)
compares parameterless callbacks because that version uses a different contact stream layout.

The [contact velocity probe](../tests/physics3d/ContactVelocityProbe.cs) checks a swept
sphere against static, dynamic and kinematic boxes, including a queued impulse. Put the
file in `Assets` in an empty Unity 2020.3 project under `work/` with
`com.unity.modules.physics` enabled. Run the editor with
`-batchmode -nographics -noaudio -quit -executeMethod ContactVelocityProbe.Run`.
The [scene test](../tests/physics3d/scene_test.cpp) checks the measured values.

The [force probe](../tests/physics3d/ForceProbe.cs) supplies the reference values in the C++ test.
It uses Unity 2020.3's editor because Unity 6 uses a different Rigidbody binding ABI.
To repeat it, put the file in `Assets/Editor` of an empty project
under `work/` with `com.unity.modules.physics` enabled. Run the editor with
`-batchmode -nographics -noaudio -quit -projectPath <project> -executeMethod ForceProbe.Run -logFile <log>`.
The `FORCE` lines give world velocities after each simulation step, sleep state before it
and the inertia and spin changes from setting rotation locks.

### CharacterJoint

The [component](../runtime/physics3d/character_joint.cpp) loads class 144 and resolves its
`m_ConnectedBody` reference. `Instantiate` remaps references inside the clone. The
[Unity 2020 bindings](../runtime/bindings/character_joint.cpp) support `Joint.connectedBody`,
anchors, automatic anchor configuration, axes, twist and swing limits and their springs,
collision and preprocessing. An explicit null body attaches to the world. A missing, inactive
or retired body suspends the constraint.

Joints active at load enter PhysX in serialized path ID order across the whole scene.
The [Unity 2020 probe](../tests/conformance/2020/probes/joint-lifetime.md) interleaves
four active joints across two roots and releases them in each direction.
Joints in an inactive hierarchy enter in sibling order when the hierarchy becomes active.
The [scene probe](../tests/conformance/probes/physics3d-joint-scene-order.md) checks both
orders by enabling a second chain after the first group releases its constraints.
Instantiated prefabs submit each copy's joints in source path ID order.
The order affects the first solver step on branched chains. Cloning still creates the
components in hierarchy order, and runtime joints keep their creation order.

Each joint uses a PhysX D6 constraint with locked translation. The owner's local twist axis and
swing axis define X and Y. The joint captures the relative rotation and automatic anchor
when connected, or once scene loading or cloning has wired the bodies. Posing a
[chain](../tests/conformance/probes/physics3d-joint-chain.md) before its first physics step
or reassigning the same body preserves that frame. In Unity 2020, writing
[`axis`, `swingAxis` or `autoConfigureConnectedAnchor`](../tests/conformance/probes/physics3d-joint-axis.md)
uses the current relative rotation as the new rest pose, even for a same-value write.
Axis writes refresh the automatic `connectedAnchor` getter while the solver keeps its
previous pivot until an anchor or connection edit. Positive owner spin reaches the low
twist limit, as measured by the
[Unity probe](../tests/conformance/probes/character-joint.md). Manual anchors scale with each
Transform. On a jointed body, [switching motion or collision detection mode](../tests/conformance/probes/physics3d-joint-switch.md)
keeps the actor and its constraints in place, including when a layer changes in the same step. Rebuilding only the joints on a changed body
would reorder them relative to other branches and change the first solver step. Motion changes on bodies without
joints keep the existing rebuild path to preserve contact ordering.

For both paths, entering kinematic mode clears dynamic motion. Release retains velocity from the last
completed move and cancels pending targets. Explicit velocity assignments after release take
precedence. Mass or shape changes still replace the actor and preserve the reference pose.
Removing an actor releases its constraints first. Removing a joint releases it on the next sync.
When a hierarchy is disabled and reactivated before sync, each reactivated joint
receives a fresh constraint even if its Rigidbody keeps the same actor. The old
constraints retire in disable order. The [Unity 2020 joint lifetime probe](../tests/conformance/2020/probes/joint-lifetime.md)
checks how PhysX reuses their slots on a later step.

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
hit shape's optional collider identifier. Shapes with identical surface values share a PhysX material within the scene.
Call `step` once per fixed interval.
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
Per-collider cooking options and other joint types are future work. There is no claim of
Unity parity or cross-platform bitwise determinism.

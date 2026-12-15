# Physics3D scene backend

[Scene](../runtime/physics3d/scene.h) is a standalone, single-threaded CPU physics backend. The
`RADICAL_PHYSICS3D` CMake option defaults to `OFF`. With it off, Radical skips the SDK download,
compilation and tests. With it on, the scene library and test are available independently of the
player. No player, Physics2D or managed APIs use the backend yet.

## Build and test

On the PC, use a separate build folder so ordinary builds keep their existing settings.

```sh
cmake -G Ninja -B work/physics3d -DRADICAL_PHYSICS3D=ON
cmake --build work/physics3d --target radical_physics3d_test -j5
ctest --test-dir work/physics3d -R '^physics3d$' --output-on-failure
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

## Scene contract

Create, use and destroy scenes on one thread. Live scenes share the SDK. Each scene owns its
actors and can be destroyed independently. Supply positions in metres, positive shape dimensions
and unit quaternions. A body has one centred box, sphere or Y-axis capsule and uses a shared
material (static and dynamic friction 0.6, zero restitution). Call `step` once per fixed interval.
It completes the simulation and fetches results before returning.

Each of the 32 layers has one bit. Both bodies' masks must admit the other layer for contact.
Raycasts, sweeps and overlaps select layers independently. A zero query mask selects nothing.
Raycasts and sweeps report the closest body, including initial overlaps. Overlap order is unspecified.
The [tests](../tests/physics3d/scene_test.cpp) exercise simultaneous scenes, removal, filtering,
rotated capsules and 128 bodies settling on a floor.

Unity component loading, bindings, fixed-update scheduling, transform sync, events, mesh cooking,
controllers, joints and CCD are future work. There is no claim of Unity parity or cross-platform
bitwise determinism.

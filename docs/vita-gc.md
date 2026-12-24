# The PS Vita GC platform layer

Platform hooks for upstream MIT Boehm GC (`bdwgc 8.2.8`) compiled as a single translation unit by `runtime/dn2cpp/dn2cpp_vita_gc.c` (`runtime/dn2cpp/dn2cpp_vita.cmake`) for the `dn2cpp` Vita backend ([aot-runtime.md](aot-runtime.md)).

| Path | Role |
|---|---|
| `runtime/dn2cpp/gc/vita_platform.inc` | `PLATFORM_STOP_WORLD`, `PLATFORM_GETMEM`, `GC_get_stack_base`, `sceKernelCreateThread` & `GC_register_my_thread` wraps |
| `runtime/dn2cpp/gc/vita_core_fence.h` | Cross-core `dmb ish` release/acquire fence after world stop |
| `runtime/dn2cpp/gc/vita_mem_arena.h`, `vita_world_stop.h` | Pure-C heap arena & stop flag (PC unit-tested by ctest `vita_gc`) |
| `runtime/dn2cpp/gc/vita_gc_profile.h` | Per-phase world-stop timing (`RADICAL_GC_PROFILE=1\|2`) |
| `runtime/dn2cpp/gc/roots_verify.inc`, `barrier_verify.inc` | Unscanned-root (`RADICAL_GC_VERIFY_ROOTS=1`) and PC missed-barrier (`RADICAL_GC_VERIFY_BARRIERS=1`) verifiers |
| `runtime/dn2cpp/gc/shim/sys/mman.h` | Empty shim for `bdwgc` |

## Kernel invariants and design

- **Safe eboot required:** Real Vita hardware refuses `SCE_KERNEL_THREAD_ATTR_VM` (`0x8002000E`) on `UNSAFE` eboots (`0x2F…01`). All Radical VPKs (game, probes, console agent) are built safe (`-s`, `0x2F…02`). Safe eboots can access `ux0:data/`, `ux0:radical-data/`, `ur0:data/libshacccg.suprx`, and `app0:`, but cannot see `ux0:app/` or system folders — hence `pack.py` requires `vita.data` and `vita.texture_pack` under `ux0:radical-data/`.
- **VM thread stop & context read:** Under the allocation and dirty-bit locks, `GC_stop_world` suspends every registered thread with `sceKernelSuspendThreadForVM` and reads CPU (`0x58` B) + VFP (`0x108` B) registers via **libkernel's** `sceKernelGetThreadContextForVM` (NID `0x22C9595E`; the raw syscall `_sceKernelGetThreadContextForVM` fails with `0x80022005` on hardware). Verifies `sp` against registered bounds (retrying up to 4 times after 1 ms before aborting), scans `r0–r12`, `lr`, `d0–d31`, and stack `[sp..cold_end]`.
- **Cross-core memory ordering (`vita_core_fence.h`):** After suspending mutators, three high-priority non-GC helper threads pinned to user cores 0–2 each execute `dmb ish` and increment a counter; the collector waits (2 s timeout -> abort) and runs `dmb ish`, guaranteeing ARMv7 visibility of mutator stores before scanning.
- **Kernel-block heap (`GET_MEM`):** Allocates directly from kernel memory (never newlib `malloc`, which a stopped mutator could hold): 1 MiB-aligned `USER_MAIN_PHYCONT_RW` chunks first while keeping a 6 MiB phycont reserve (`RADICAL_PHYCONT_RESERVE_BYTES`), then 4 MiB `USER_RW` blocks (or dedicated blocks for >= 4 MiB requests).
- **Thread stacks:** Managed code runs on a 4 MiB pthread (`GC_stackbottom` at top). `__wrap_sceKernelCreateThread` enforces `SCE_KERNEL_THREAD_ATTR_VM` and a minimum stack >= 64 KiB (256 KiB in `game.cmake`, `RADICAL_MIN_THREAD_STACK_KB=256`) so `GC_clear_stack` never overflows into pthread-embedded's 4 KiB default stack / kernel TLS word 5 (also checked by the stop watchdog).
- **Static roots (`dn2cpp_roots`):** Registers only the `dn2cpp_roots` section (`GC_DONT_REGISTER_MAIN_STATIC_DATA=1`, `DN2CPP_GC_STATIC_ROOT`), avoiding scanning multi-MiB pointer-free static blobs (`DN2CPP_GC_DATA_SEGMENT_ROOTS=1` restores full data-segment scan). Runtime verifies `__stop_dn2cpp_roots` lies inside the relocated data segment reported by `sceKernelGetModuleInfo`.

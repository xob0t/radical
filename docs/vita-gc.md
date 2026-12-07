# The PS Vita GC platform layer

Boehm (bdwgc) leaves stopping the world, getting memory and finding a thread's stack to the platform. On the PS Vita
those are Radical's: `runtime/dn2cpp/gc/`, compiled into one translation unit with upstream MIT bdwgc 8.2.8 by
`runtime/dn2cpp/dn2cpp_vita_gc.c` (`runtime/dn2cpp/dn2cpp_vita.cmake`), for the dn2cpp runtime, the Vita's AOT backend
([aot-runtime.md](aot-runtime.md)). The layer was first written and measured for Unity's libil2cpp and its bdwgc fork
(the retired "Vita gate 1" track, whose test program and libil2cpp build are no longer in the repo); the findings below
are about the kernel, the console and bdwgc, and hold for dn2cpp's build as they did for that one.

| Path | What |
|---|---|
| `runtime/dn2cpp/gc/vita_platform.inc` | Stop the world (`PLATFORM_STOP_WORLD`), the heap (`PLATFORM_GETMEM`), `GC_get_stack_base`, the `sceKernelCreateThread` and `GC_register_my_thread` wraps, retry stats |
| `runtime/dn2cpp/gc/vita_core_fence.h` | The cross-core release and acquire after every stop |
| `runtime/dn2cpp/gc/vita_mem_arena.h` | The heap arena over kernel memory blocks (pure C, tested on PC) |
| `runtime/dn2cpp/gc/vita_world_stop.h` | The collecting thread's stop-the-world flag (pure C, tested on PC) |
| `runtime/dn2cpp/gc/vita_gc_profile.h` | `RADICAL_GC_PROFILE`: each stop of the world timed in its phases |
| `runtime/dn2cpp/gc/shim/sys/mman.h` | An empty `sys/mman.h` for bdwgc's include (the Vita has no mmap) |
| `tests/dn2cpp/vita_gc_test.cpp` | PC unit tests of the arena and the stop flag (`ctest`: `vita_gc`) |

dn2cpp calls a write barrier (`GC_end_stubborn_change`) before every reference store into the heap, so Boehm runs in
its incremental mode with a manual VDB: each stop of the world rescans the roots, the stacks and the marked objects on
the pages the barriers dirtied, not the whole heap ([vita-game.md](vita-game.md), "The GC"). A pack's `vita.gc_time_slice_ms` of 0 builds the GC that
stops the world for each collection's whole mark.

## Decisions

- **Boehm: Unity's single-file build plus our platform layer, as one translation unit** (`runtime/dn2cpp/dn2cpp_vita_gc.c` includes bdwgc's `extra/gc.c`, then `vita_platform.inc`; first written for Unity's bdwgc fork). bdwgc configures itself as NOSYS ARM32 with `GC_PTHREADS` over pthread-embedded, with Unity's defines from Unity.IL2CPP.Bee.BuildLogic. bdwgc's own hooks select our pieces: `PLATFORM_STOP_WORLD`, `PLATFORM_GETMEM`, `PLATFORM_GC_REG_STORAGE_SIZE` and `HAVE_GET_STACK_BASE`. Atomics use GCC's builtins (`GC_BUILTIN_ATOMIC`). Its `sys/mman.h` include is satisfied by an empty shim.
- **GC thread stop: the kernel's VM suspend.** The calls are `sceKernelSuspendThreadForVM`, libkernel's `sceKernelGetThreadContextForVM` and `sceKernelResumeThreadForVM`, the ones PlayStation Mobile's Mono runtime stopped threads with. They only act on threads created with `SCE_KERNEL_THREAD_ATTR_VM` (0x04000000). The link wraps `sceKernelCreateThread` to add that attribute to every thread, pthread-embedded's included. A console refuses that attribute to an UNSAFE eboot, so every VPK that links the GC is built safe. The collector holds the allocation lock and suspends every other registered thread. For each one it takes a complete snapshot in one context read, core registers (r0–r12, sp, lr) and VFP registers (d0–d31) together, and checks sp against the stack bounds recorded when the thread registered (a `--wrap` of `GC_register_my_thread`, and `GC_stop_init` for the initial thread). It then scans each stack from the saved sp to its cold end plus the saved registers, and resumes the threads. The snapshot lives in the thread's own `GC_Thread_Rep` (`PLATFORM_GC_REG_STORAGE_SIZE`), so there is no thread limit. A collection never marks from a partial root set. If a suspend, context read or sp check fails, every thread stopped so far is resumed and the stop is retried after 1 ms. After four failed attempts the collector aborts, naming the thread and the kernel's code. The dirty-bit lock is held while threads are suspended, as upstream does. pthread-embedded's `pthread_t` points at its thread record, whose first field is the SceUID; `GC_stop_init` checks this. Other options were considered:
  - one mutator thread only: it breaks `Thread` and the finalizer thread, and games use threads;
  - cooperative safepoints: IL2CPP emits none, so this would need converter changes;
  - `sceKernelSendSignal`: it is not asynchronous, it only wakes `sceKernelWaitSignal`.
  Evidence that the VM calls work for homebrew on a console: Vita3K's console test suite ([VitaAutotests](https://github.com/Vita3K/VitaAutotests), `tests/kernel/forvm_attr_refusal.c` and its `.expected`, recorded on a Vita) creates threads with and without the attribute. The VM suspend stops the ones with it (status 0x100, no progress over 250 ms) and refuses the others with 0x80020008. Its VPK is built safe, and our own probe confirmed on the console that this is what matters ("On a console").
- **The GC heap is kernel memory blocks, not newlib's heap.** A mutator can be stopped while it holds newlib's malloc lock, and a collector that needs memory while the world is stopped must not wait for that lock. `GET_MEM` is always called under the allocation lock. It allocates 1 MiB-aligned arena chunks from `USER_MAIN_PHYCONT_RW` (phycont) first while leaving a 6 MiB phycont reserve (`RADICAL_PHYCONT_RESERVE_BYTES`, #217), then falls back to carving small requests from 4 MiB `USER_RW` blocks and giving requests of 4 MiB or more a block of their own. In game VPKs, newlib's C heap defaults to 192 MiB (`RADICAL_VITA_HEAP_MB`, overridden with `--vita-heap-mb`; `hosts/vita/game.cmake`).
- **Thread stacks: never under 64 KB (256 KiB in game VPKs).** When this layer was first brought up on libil2cpp, pthread-embedded's 4 KB default stack caused Boehm's `GC_clear_stack` (which scrubs 8 KB below sp on every allocation) to overflow into another thread's kernel TLS on Vita3K, flipping TLS word 5 ("no wait") so `sceKernelLockLwMutex` failed with `CAN_NOT_WAIT` and `malloc` returned NULL (13 of 26 Vita3K runs failed this way before the fix). The `sceKernelCreateThread` wrap therefore enforces at least 64 KiB (`RADICAL_MIN_THREAD_STACK`, raised to 256 KiB via `RADICAL_MIN_THREAD_STACK_KB=256` in `hosts/vita/game.cmake`), and every GC collection still runs the watchdog that checks TLS word 5 of each stopped thread and logs a non-zero value.
- **Managed code runs on a pthread with a 4 MB stack**, started from `main`. The kernel main thread's stack is small and fixed, and the thread must be created after the `sceKernelCreateThread` wrap is in place. Its stack top becomes Boehm's `GC_stackbottom`.
- **GC roots: the `dn2cpp_roots` section, not the data segment.** Every global that can hold a GC reference carries dn2cpp's `DN2CPP_GC_STATIC_ROOT`, which puts it in the `dn2cpp_roots` section (the transpiler marks each static field whose type holds references; the runtime marks its own root globals), and the dn2cpp patch registers only that section (`dn2cpp_gc.cpp`; bdwgc's own registration is off with `GC_DONT_REGISTER_MAIN_STATIC_DATA`). T2D's data segment is 4.7 MiB, 3.9 MiB of it `<PrivateImplementationDetails>` array-initializer blobs with no pointers in them; its `dn2cpp_roots` is 7 KiB. Every collection marks from its roots, and an incremental one does it again at each mark's end with the world stopped, so scanning the whole segment held that stop at 36–41 ms on a console; with the section it is under 4 ms (2026-12-05). `radical.log` names both ranges (`dn2cpp: GC static roots: ...`); `DN2CPP_GC_DATA_SEGMENT_ROOTS=1` scans the whole data segment again. `RADICAL_GC_VERIFY_ROOTS=1` checks the choice: at every finished mark it scans the rest of the data segment for references to objects the mark left unmarked, and logs each such global by its offset from `__data_start` (`runtime/dn2cpp/gc/roots_verify.inc`, with a self-test). The segment's end comes from `sceKernelGetModuleInfo`, and `__stop_dn2cpp_roots` must lie strictly inside it (the runtime fails at start otherwise): `vita-elf-create` writes no relocation for a symbol one past a segment, so `_end` keeps its link address while `__data_start` moves with the segment. The console doesn't load it at the same place every run: in the runs on 2026-12-04 it was 0x30000 or 0x130000 above its link address, and when roots ended at `_end`, the top of `.bss` went unscanned: in T2D, `List<Pad.Reader>.s_emptyArray` and `List<PlayerAction>.s_emptyArray` were freed and their memory reused, and InControl threw `ArrayTypeMismatchException` (2026-12-04, on a console).

## On a console (2026-11-30)

### The first run: VM threads refused

The first console run of a GC build (radical#29, on a PS Vita) stopped before the runtime started. The host's probe showed that the kernel refused `SCE_KERNEL_THREAD_ATTR_VM` with `SCE_KERNEL_ERROR_ILLEGAL_ATTR` (0x8002000E), at both 64 KiB and 4 MiB of stack. Without the attribute, threads were created. The GC's `__wrap_sceKernelCreateThread` adds the attribute to every thread, so no thread could be created, and `pthread_create` returned EAGAIN. Vita3K doesn't check the attribute, which is why every emulator run had passed.

### What the kernel wants: a safe eboot

VitaAutotests creates VM threads on a Vita (`forvm_attr_refusal`). Its VPK differs from ours in one way that matters: `vita_create_self` without `UNSAFE`, so vita-make-fself gets `-s` and writes authid 0x2F00000000000002 ("safe homebrew"). Ours were all built `UNSAFE` (authid 0x2F00000000000001), which HENkaku gives extended permissions. Both builds use the same SDK, the default SFO and no VM-mode setup call.

A probe VPK (vmprobe, retired with the libil2cpp track) separated the hypotheses. It is one source built twice, safe and UNSAFE, and was run on a PS Vita, under that console's lock. Every run below is on that console; the UNSAFE probe's refusal there is the one #29 saw on another console.

| | safe (0x2F…02) | UNSAFE (0x2F…01) |
|---|---|---|
| create with `ATTR_VM`, any CPU mask (0, core 0, core 1, all) and priority (default, 0x70, 0xA0) | created | 0x8002000E |
| create without it | created | created |
| `ATTR_VM` plus an unknown bit (0x00080000) | 0x8002000E | 0x8002000E |
| load `ur0:data/libshacccg.suprx` | loaded | loaded |
| `ux0:data` | read and write | read and write |
| a top-level folder such as `ux0:radical-data` | read and write | read and write |
| `ux0:app` | hidden (0x80010002) | read |
| entries listed in `ux0:` | 13 of the 29 | 29 |

So the refusal comes from the UNSAFE authid, not from the stack, CPU mask, priority, SDK version or SFO. A safe eboot still gets what Radical uses: the Cg compiler module, and its own and the game's data folders. Radical's VPKs are built safe:
- the game (`hosts/vita/game.cmake`);
- the engine probes (`hosts/vita/vita.cmake`);
- the console agent (`tools/vita-console/agent/agent.cpp`).

A safe app can't see `ux0:app` or the system's folders, and nothing of ours reads them.

#### What a safe eboot can open

The probe's second version opened more folders (2026-11-30, safe eboot):

| folder | safe eboot |
|---|---|
| `ux0:data`, `ux0:radical-data` and folders inside them | read and write |
| `ur0:data` (`libshacccg.suprx`), `app0:` | read |
| `ux0:` itself, `ur0:`, `uma0:` | listed |
| `ux0:app`, `ux0:appmeta`, `ux0:user`, `ux0:picture`, `ux0:temp` | missing (0x80010002) |
| `imc0:`, `grw0:` | no such device on this console (0x80010013) |

So a port puts the game's files inside `ux0:radical-data`. `tools/recovered/pack.py` refuses a pack whose `vita.data` or `vita.texture_pack` is anywhere else (`vita_target` 4, [game-pack.md](game-pack.md)). `ux0:data` is readable too, but it holds the saves (`ux0:data/radical`) and the run settings (`ux0:data/radical-game`). On Vita3K it is also a separate folder for each instance, so `vita_emu.sh` can't stage game data there.

### The context read: libkernel's call, not the syscall

With VM threads, the probe's first context read failed every time with `SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS` (0x80022005). It called `_sceKernelGetThreadContextForVM` (SceThreadmgr, NID 0x377094D5), the syscall, with both register blocks on the caller's stack, as the GC did. libkernel's `sceKernelGetThreadContextForVM` (SceLibKernel, NID 0x22C9595E), which VitaAutotests uses, returns 0 with the same arguments. Vita3K accepts both. `gc/vita_platform.inc` now calls libkernel's.

What the probe read through it on the console, from a VM thread on core 0 with known values in r4–r11 and d8–d15, read from the main thread on core 1:
- **Spinning in its own code, 500 rounds.** Every suspend returned 1 and every read and resume 0. r4–r11, d8–d15 and sp were right in every sample. The thread's counter never moved between the suspend and the read, so the suspend returns only once the thread has stopped. Times: suspend 16 µs on average (35 max), read 13 µs (43 max), resume 8 µs (73 max).
- **Blocked in `sceKernelWaitSema`.** pc and lr are in the kernel's import code (0xE000xxxx), and sp is on the thread's own stack. r4–r11 and d8–d15 hold the thread's values: the registers a thread asleep in a syscall keeps are its own. This was the open "register coherence" question.
- The register blocks are the sizes Vita3K uses (cpu 0x58 bytes, vfp 0x108); a wrong size would fail the read.

### Every register the GC scans

The GC scans r0–r12, lr and d0–d31 from the context read, not just the callee-saved ones. The probe's second version (run twice on the console) checks every one of them. Each test prints `RESULT <test>: PASS`, `FAIL` or `INCOMPLETE`, with the samples it completed and the cores the threads ran on. A test that completed fewer samples than planned, or whose collector didn't run on the core it was pinned to, is INCOMPLETE, not PASS.
- **Interrupted asynchronously** (`regs`): the thread seeds r0–r12 and d0–d31 with known values, then spins on `ldr pc, [sp]`, a loop that writes no register. The collector, pinned to another core, suspends it after a random delay. 5,000 rounds for each of the three mutator cores, with and without a higher-priority thread on the same core that overwrites d0–d31, so the kernel must switch VFP state under the thread. Both runs: every register and sp right in all 30,000 samples. A preempted thread's registers are all its own.
- **Blocked in `sceKernelWaitSema`** (`wait`, 10 times on each core): r4–r11, d8–d15 and sp are the thread's. r12, d0–d7 and d16–d31 are not: the kernel returns r12 = 0xC43 and `0x7ff8dead7f80dead` in those VFP registers, in every sample. This is the d16 mismatch VitaAutotests saw. Those registers are caller-saved (AAPCS), so they hold nothing live across a call: a value the thread still needs after the call is in a callee-saved register or on its stack, and both are scanned.

So scanning all of them is sound. A preempted thread's registers are all exact. In a thread blocked in a call, the caller-saved ones are dead, and the kernel's filler values aren't heap addresses, so they keep nothing alive.

### Memory ordering across cores

The collector suspends a thread that runs on another core, then reads its stack and the heap from its own core. ARMv7 makes a store visible to another core in order only after a barrier on the core that made it. The question is whether the kernel's suspend path runs such a barrier before the suspend returns. The kernel's code isn't ours to read, so this is measured, and the GC makes its own barrier anyway.

**Measured** (`order` in the probe). The mutator, pinned to core A, runs a loop with no barrier: r7 = r4 + 1, eight stores to eight other cache lines to fill the store buffer, then r7 to a stack slot, r7 to a heap word, and finally r4 = r7. The collector, pinned to core B, suspends it after a random delay and reads both words at once, before the context read. From the stopped pc it knows what each word must hold: r4, or r7 once that store has executed. 100,000 rounds for each of the six ordered core pairs, so 600,000 per run, two runs. About 23% of the samples stopped between the stores, where a stale value would show. Neither run found a word older than the registers said, or newer, or changing while the thread was suspended. On this console, a successful `sceKernelSuspendThreadForVM` returns only after the target's earlier stores are visible to the caller.

**Why the GC adds its own release anyway.** That is the kernel's behaviour, not its contract. Suspending a running thread on another core takes an interrupt to that core and a context switch there. The register test shows the saved context always arrives intact, so the kernel orders its own hand-off. Whether that ordering also covers the thread's earlier stores depends on code we can't read. A collector-side `dmb` doesn't fix it: the barrier has to run on the core that made the stores.

**The fence** (`runtime/dn2cpp/gc/vita_core_fence.h`). One helper thread is pinned to each user core (0–2) at the highest user priority, outside the GC. After every thread is suspended and read, `GC_stop_world` wakes all three. Each runs `dmb ish` on its core and then bumps its counter. The collector waits for the three counters to move and runs its own `dmb ish`. A store made on core c before the stop comes before that core's helper barrier in program order. That barrier orders it before the helper's counter store, and the collector's barrier after reading the counter orders it before the scan. This is message passing with a barrier on each side, which ARMv7 guarantees, and a DMB is cumulative, so it also covers stores that core c only observed. A thread stopped on the collector's own core is covered by the collector's barrier. The helpers are never suspended. If one doesn't answer within 2 s, the collector aborts rather than scan a possibly stale stack.

What it costs, from the probe (`order fenced` and `order fence only`, 60,000 rounds each in the second run): 100 µs on average, at most 0.9 ms. While the fence runs, the mutator resumes storing within 6.7 ms at worst; without it, within 4.4 ms at worst. The first run's fenced test twice found a mutator on core 2 that hadn't stored again 200 ms after its resume (it had run again within the next second). The second run, which logs the threads' scheduler state if that happens, saw no stall in 120,000 fenced rounds. The GC doesn't wait for a resumed thread to run, so a stall like that would delay the thread, not the collection. In gate 1 on the console the fence costs about 0.11 ms per stop: 38–42 ms per non-incremental run and 431–457 ms per incremental run, about 1.7% of the test's time.

The wrap now prints a line naming the cause if the kernel refuses the attribute (`vita_platform: the kernel refuses SCE_KERNEL_THREAD_ATTR_VM ...`).

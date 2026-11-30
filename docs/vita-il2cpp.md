# Vita gate 1: Unity 6 IL2CPP on vitasdk

The question: can Unity 6000.0.60f1's IL2CPP output, with its libil2cpp runtime and Boehm GC, run on the PS Vita when built with the open vitasdk toolchain against our own Baselib and OS layer, and what does it cost?

Status (2026-11-29): it does, on Vita3K. A C# test program covering the runtime features a Unity game leans on compiles, links and runs to the end, and all 116 checks pass with both the non-incremental and the incremental GC. After the thread stack fix below, all 8 consecutive runs (5 non-incremental, 3 incremental) were clean, and after the review fixes 5 more (3 and 2). Thread stop for the GC uses the kernel's VM thread-suspend calls, and holds up under a four-thread allocation stress with thread churn (245 collections in 3 s, each started on whichever thread ran out of heap). On a console (2026-11-30) it stops at its first thread: the kernel refuses the VM thread attribute ("On a console" below).

## What is where

| Path | What |
|---|---|
| `tests/vita-il2cpp/VitaTest.cs` | The test program (our code). |
| `tools/vita-il2cpp/convert.py` | Windows: Roslyn, then UnityLinker, then `il2cpp.exe --convert-to-cpp`, all from the Unity extraction. Writes `work/vita-il2cpp/{managed,linked,cpp,data}`. |
| `tools/vita-il2cpp/build.sh` | Copies sources to green and builds the VPK in the `vitasdk/vitasdk` image. `--variant NAME -- <cmake args>` builds side variants. |
| `tools/vita-il2cpp/emu.sh` | Runs the VPK headless on green's Vita3K instance 40 and fetches the logs. Every mode takes the `vita3k-40` lock and holds it through cleanup (a trap stops our containers); it refuses an instance another session owns. `--gdb '<cmd>'` attaches the guest debugger, `--hostgdb` runs Vita3K itself under host gdb (via `emu_hostgdb_remote.sh`), `--scenario NAME` runs a fault scenario that must abort. |
| `tools/vita-il2cpp/size_report.py` | Bytes per section and origin, from the linker map. |
| `tools/vita-il2cpp/callers.sh`, `disasm_calls.sh` | On green: who calls a function in the ELF, and the calls in a function. |
| `il2cpp-vita/` | The port: CMake build, platform config, our Baselib, `os/Vita`, the Boehm platform layer, and the host. |

Repeat the whole run:

```
python -I tools/vita-il2cpp/convert.py --unity <Unity 6000.0.60f1>
bash tools/vita-il2cpp/build.sh --unity <Unity 6000.0.60f1>    # default: -O2, non-incremental GC
bash tools/vita-il2cpp/emu.sh --seconds 120        # results in work/vita-il2cpp/emu/<run>/log.txt
bash tools/vita-il2cpp/build.sh --unity <Unity 6000.0.60f1> --variant inc -- -DRADICAL_GC_INCREMENTAL=ON
bash tools/vita-il2cpp/emu.sh --variant inc --seconds 120
python -I tools/vita-il2cpp/size_report.py work/vita-il2cpp/out/radical_il2cpp_test.map
```

`--unity <root>` is the extracted Unity 6000.0.60f1, the folder that holds `Editor/`. There is no default; `RADICAL_UNITY` stands in for it when set.

## The test program

It logs every line through a native `rt_log` to `ux0:data/radical-il2cpp-test/log.txt` and to `sceClibPrintf`. It covers:
- strings and formatting, and number parsing;
- generics, including generic virtual methods and generic structs;
- interfaces, delegates, closures and events;
- exceptions: thrown and caught, nested, finally, filters, rethrow, null reference, array bounds, invalid cast, divide by zero and stack traces, plus one thrown in a managed callback that unwinds through a C frame;
- boxing, arrays, List, Dictionary, HashSet, LINQ and iterators;
- static constructors and their order;
- P/Invoke into `__Internal`: a homogeneous float struct return, a struct returned through a hidden pointer, strings and a managed callback;
- System.IO files, GUIDs and the clock;
- threads with Monitor locks, Wait/Pulse, Interlocked, events and ThreadLocal;
- finalizers and weak references;
- `GC.Collect` with a large live graph (262,143 nodes plus 4 MB of arrays) while about 93 MB of garbage is allocated, checked afterwards;
- a second thread holding a list only in its locals while the main thread forces 40 collections;
- four allocating threads plus thread churn for 3 s, with every collection started by whichever thread runs out of heap;
- our Baselib against its headers' contracts: semaphore saturation, timed waits (zero, short, and one longer than 32 bits of microseconds), thread join with a deadline, page allocation and its refusals, aligned realloc;
- C# arithmetic the emitted C++ must keep: shift-count masking, signed and unsigned shifts and division, float-to-int conversions;
- a collection whose thread-context reads fail twice (the stop is retried after resuming everything);
- benchmarks.

Fault scenarios (`emu.sh --scenario NAME`) replace the test with a case that must abort with a clear message: `gc-context-abort` (every context read fails: four attempts, each resuming the stopped threads, then an abort) and `sema-invalid-abort` (a semaphore uid that names nothing: Baselib aborts with the kernel's code).

## Decisions

- **Converter target: `--platform=Android --architecture=ARMv7`, profile `unityaot-linux`.** il2cpp.exe has no Vita target, and the C++ it writes for 32-bit ARM Linux-like targets is what we need. Android ARMv7 is the one 32-bit ARM target of this release known to convert (rubinite-vita's Android build used it). The generated code doesn't depend on Android; libil2cpp is configured as its own target (next point). Null checks and array bounds checks are on, as in Unity's defaults. The Vita has no signals, so a null dereference can only become a NullReferenceException through an explicit check.
- **libil2cpp sees the Vita as its own POSIX target.** `IL2CPP_USE_PLATFORM_CONFIG=1` makes `os/c-api/il2cpp-config-platforms.h` include our `il2cpp-vita/config/il2cpp-config-platform.h` first and take its "defined externally" branch. That header sets `IL2CPP_TARGET_VITA` and `IL2CPP_TARGET_POSIX`. It also selects libil2cpp's generic memory-mapped file (the metadata is read into memory), disables sockets, and turns on the class libraries' POSIX PAL over newlib. Where `os/Posix` relies on what vitasdk lacks, libil2cpp's own `IL2CPP_USE_PLATFORM_SPECIFIC_*` switches hand the module to `il2cpp-vita/os/Vita`: Time (process clock and RTC), Console, Path (`app0:`/`ux0:` devices), Cryptography (`sceKernelGetRandomNumber`) and StackTrace (libgcc's ARM EHABI unwinder). Image and a few stubs are ours too: socket startup, `posix_memalign` and `readlink`. No Unity file is patched.
- **Our Baselib** (`il2cpp-vita/baselib`) is the platform header set Baselib asks for, plus about 50 functions on sceKernel, newlib and pthread-embedded. The link errors listed which ones. They cover the timer, system semaphores (kernel semaphores), threads and TLS (pthreads), memory (newlib) and errors. Dynamic libraries always fail, because P/Invoke `__Internal` links directly. The Vita has no futex, so Baselib's own semaphore-based locks, events and condition variables are used (`PLATFORM_HAS_NATIVE_FUTEX 0`). Every kernel result is classified as the header's contract says:
  - **Semaphores.** Acquire accepts only a taken token. Timed waits run against a 64-bit monotonic deadline in chunks of at most a second, and only `WAIT_TIMEOUT` is retried. Try-acquire treats `SEMA_ZERO` as empty. Release saturates at the maximum: on `SEMA_OVF` it signals what still fits. Any other result aborts with the kernel's code.
  - **Thread join** waits for a per-thread completion semaphore against the deadline. It reports `Timeout`, `ThreadCannotJoinSelf` or a failed `pthread_join` through ErrorState, and frees the wrapper only after a successful join.
  - **Heap.** Allocation failures and invalid alignments abort, as the header specifies, and aligned realloc frees the old block only after the new one holds the data.
  - **Pages.** Size, count and alignment are validated, with overflow checked before multiplying or narrowing. Only ReadWrite pages can be honoured, because kernel memory for user code is committed and can't be protected. Reserved, NoAccess, ReadOnly and the executable states raise UnsupportedPageState. Allocations are recorded, so SetPageState and ReleasePages can report a bad range. libil2cpp itself doesn't use page allocation.
  - **TLS.** A failed `pthread_setspecific` aborts.
- **Toolchain: `vitasdk/vitasdk` (GCC 15.2, C++17) on green, Thumb-2, hard float, default `-O2`.** The `atamanenko/vitasdk-softfp` image rubinite uses has GCC 10.3 and the soft-float ABI for Android .so loading, which we don't need. The Unity code is built with the flags Unity's own GNU toolchain uses: `-fno-strict-overflow -fwrapv -ffp-contract=off -fno-strict-aliasing -fexceptions`. Without wrapping signed overflow, GCC miscompiles C#'s wrapping arithmetic: an unchecked 64-bit multiply returned 0x7FFFFFFFFFFFFFFF, and `double.Parse("2.5")` gave 1.5.
- **Short enums stay.** vitasdk, its newlib and its libstdc++ all use variable-size enums (`Tag_ABI_enum_size: small`). Baselib asserts that every enum is 4 bytes, to protect the ABI of its prebuilt binaries. Our Baselib is built from source with the same flags as everything that calls it, so the force-included `config/radical-prefix.h` redefines that assertion's macro. No managed-mirror struct in libil2cpp has an enum-typed field; IL2CPP emits managed enums as fixed-width integers.
- **Boehm: Unity's single-file build plus our platform layer, as one translation unit** (`il2cpp-vita/gc/vita_gc.c` includes Unity's `extra/gc.c`, then `vita_platform.inc`). bdwgc configures itself as NOSYS ARM32 with `GC_PTHREADS` over pthread-embedded, with Unity's defines from Unity.IL2CPP.Bee.BuildLogic. bdwgc's own hooks select our pieces: `PLATFORM_STOP_WORLD`, `PLATFORM_GETMEM`, `PLATFORM_GC_REG_STORAGE_SIZE` and `HAVE_GET_STACK_BASE`. Atomics use GCC's builtins (`GC_BUILTIN_ATOMIC`). Its `sys/mman.h` include is satisfied by an empty shim.
- **GC thread stop: the kernel's VM suspend.** The calls are `sceKernelSuspendThreadForVM`, `_sceKernelGetThreadContextForVM` and `sceKernelResumeThreadForVM`, the ones PlayStation Mobile's Mono runtime stopped threads with. They only act on threads created with `SCE_KERNEL_THREAD_ATTR_VM` (0x04000000). The link wraps `sceKernelCreateThread` to add that attribute to every thread, pthread-embedded's included. The collector holds the allocation lock and suspends every other registered thread. For each one it takes a complete snapshot in one context read, core registers (r0–r12, sp, lr) and VFP registers (d0–d31) together, and checks sp against the stack bounds recorded when the thread registered (a `--wrap` of `GC_register_my_thread`, and `GC_stop_init` for the initial thread). It then scans each stack from the saved sp to its cold end plus the saved registers, and resumes the threads. The snapshot lives in the thread's own `GC_Thread_Rep` (`PLATFORM_GC_REG_STORAGE_SIZE`), so there is no thread limit. A collection never marks from a partial root set. If a suspend, context read or sp check fails, every thread stopped so far is resumed and the stop is retried after 1 ms. After four failed attempts the collector aborts, naming the thread and the kernel's code. The dirty-bit lock is held while threads are suspended, as upstream does. pthread-embedded's `pthread_t` points at its thread record, whose first field is the SceUID; `GC_stop_init` checks this. Other options were considered:
  - one mutator thread only: it breaks `Thread` and the finalizer thread, and games use threads;
  - cooperative safepoints: IL2CPP emits none, so this would need converter changes;
  - `sceKernelSendSignal`: it is not asynchronous, it only wakes `sceKernelWaitSignal`.

  Evidence that the VM calls work for homebrew on a console: Vita3K's console test suite ([VitaAutotests](https://github.com/Vita3K/VitaAutotests), `tests/kernel/forvm_attr_refusal.c` and its `.expected`, recorded on a Vita) creates threads with and without the attribute. The VM suspend stops the ones with it (status 0x100, no progress over 250 ms) and refuses the others with 0x80020008.
- **The GC heap is kernel memory blocks, not newlib's heap.** A mutator can be stopped while it holds newlib's malloc lock, and a collector that needs memory while the world is stopped must not wait for that lock. `GET_MEM` is always called under the allocation lock. It carves small requests from 4 MB `USER_RW` blocks and gives a request of 4 MB or more a block of its own. newlib's heap is 32 MB, for libil2cpp's own allocations (`RADICAL_NEWLIB_HEAP_MB`).
- **Thread stacks: IL2CPP's 1 MB, and never under 64 KB.** libil2cpp passes its stack size (.NET's 1 MB) to pthread only with `IL2CPP_ENABLE_PLATFORM_THREAD_STACKSIZE`, which only iOS sets. Linux gets by without it on glibc's 8 MB default, but pthread-embedded's default is 4 KB, so every IL2CPP thread got a 4 KB stack. Boehm's `GC_clear_stack` scrubs 8 KB below sp in any thread that allocates, and on Vita3K each overflow landed in the next memory block, another thread's kernel TLS. That intermittently made `sceKernelLockLwMutex` fail with CAN_NOT_WAIT (TLS word 5 is the "no wait" flag), so newlib's heap lock failed and malloc returned NULL. The visible results were stalls, or a NULL `memcpy` that crashed the emulator: 13 of 26 Vita3K runs failed this way before the fix. Our config now sets the switch, our Baselib threads default to 1 MB, and the `sceKernelCreateThread` wrap raises any stack below 64 KB. Found with Vita3K under host gdb (`emu.sh --hostgdb`) and a watchdog that every collection still runs: it checks TLS word 5 of each stopped thread and logs a non-zero value. Here that value was a `GC_clear_stack_inner` frame.
- **Managed code runs on a pthread with a 4 MB stack**, started from `main`. The kernel main thread's stack is small and fixed, and the thread must be created after the `sceKernelCreateThread` wrap is in place. Its stack top becomes Boehm's `GC_stackbottom`.
- **Default GC mode: non-incremental.** Incremental mode, which a game built with Unity's incremental GC setting ships with (`IL2CPP_ENABLE_WRITE_BARRIERS`, 3 ms time slice), builds and passes too: Unity's bdwgc always defines `MANUAL_VDB`, and IL2CPP's write barriers feed it. Which one a game should use on the Vita is a memory and pause trade-off; see the measurements below.
- **Divide by zero**: IL2CPP emits no check unless a method asks (`Il2CppSetOption(DivideByZeroChecks)`), the same as Unity's own builds. Unchecked, `10 / 0` gives 2147483647 here. The test checks both cases.
- **C# arithmetic in the emitted C++** (checked in the generated code and tested at run time):
  - IL2CPP masks every shift count itself (`& 31`, `& 63`), so shifts have no C++ undefined behaviour, and `-fwrapv` covers wrapping `+ - *`.
  - Three deviations from ECMA-335 come from il2cpp.exe's output, not our build, and are the same on every IL2CPP platform. The test pins them, so a compiler or flag change shows up:
    - `int.MinValue / -1` gives int.MinValue (libgcc's `__aeabi_idiv`) instead of throwing, even with `DivideByZeroChecks`, which only checks for zero.
    - A checked `double` to `int` conversion is emitted as `if (v > 2147483647.0) throw OverflowException`, then the unchecked cast. There is no lower bound (`checked((int)-1e20)` gives int.MinValue), NaN passes (giving 0), and 2147483647.9 throws although ECMA truncates first.
    - Unchecked out-of-range conversions are unspecified in C#. Here they saturate (ARM `vcvt`), IL2CPP maps +inf to int.MinValue, and a 64-bit conversion of 1e30 gives -1 (libgcc `__aeabi_d2lz`). x64 builds give 0x80000000 and 0x8000000000000000 instead.
- **Vita3K runs use `vita3k-headless-rw`**, the vita3k-debug skill's image that reports files writable. Stock Vita3K reports every file read-only, and IL2CPP's `File.Delete` then throws. The VPK is unpacked straight into `ux0/app/RDCL00001`, not installed through a Vita3K session, so instances other sessions are running are not disturbed.

## Measurements

All timings are Vita3K on green (dynarmic JIT on an x86 server), not console numbers. Vita3K implements kernel calls in the emulator, which costs about 150 ns per call (`sceKernelGetThreadId` measures 158 ns), and its exclusive loads and stores are slow too. So lock- and syscall-heavy paths look worse than they will on hardware, and pure computation probably looks better.

**Code size** (default `-O2`, Thumb-2, `--gc-sections`; `size_report.py`, KB):

| Origin | .text | .rodata | unwind | .data | .bss |
|---|---:|---:|---:|---:|---:|
| IL2CPP output (mscorlib, System, System.Core as linked, plus the test) | 2364 | 299 | 162 | 112 | 4 |
| Unity's libil2cpp (with brotli, zlib, xxHash) | 257 | 416 | 24 | 0 | 4 |
| Boehm GC and our platform layer | 43 | 0 | 2 | 0 | 499 |
| newlib, libstdc++, libgcc, pthread-embedded | 138 | 62 | 2 | 4 | 280 |
| our OS layer, Baselib and host | 3 | 0 | 1 | 0 | 0 |
| **all** | **2805** | **777** | **190** | **117** | **787** |

The eboot.bin is 2.95 MB and the VPK 3.4 MB, with 1.07 MB of global-metadata.dat and 0.34 MB of mscorlib resources (exception texts). Compared with the 55–82 MB libil2cpp.so of rubinite's Android build, libil2cpp itself is small once unused code is dropped. Code size is the generated code, and it scales with the game. `-Os` (variant `os`) cuts the generated `.text` by 34% (2217 to 1461 KB, measured before the platform tests were added) and libil2cpp's by 33%. But it makes interface calls 2x slower (19.6 vs 9.7 ns) and Dictionary 3x slower. A per-library choice (`-Os` for cold generated code, `-O2` for libil2cpp, the GC and hot paths) is probably right for a game.

**Memory** (runs of 2026-11-29 17:32 and 17:34, after the thread stack fix; non-incremental, then incremental):
- At start, once `il2cpp_init` is done: newlib heap in use 1.9 MB (libil2cpp's metadata structures and caches), GC heap 0.25 MB, in one 4 MB block.
- Peak: GC heap 35.8 MB (non-incremental) or 47.8 MB (incremental), in 44.7 or 56.7 MB of memory blocks; newlib 3.4 MB.
- Static data plus bss: 0.9 MB. Managed threads take 1 MB of stack each, the managed main thread 4 MB.
- `il2cpp_init` takes 103 ms (incremental 120 ms).
- The GC heap never shrinks: `PLATFORM_GETMEM` memory isn't returned, and Boehm's growth policy grew the heap to about twice the live data. A game's memory budget needs `GC_set_max_heap_size` and the free-space divisor tuned. Vita3K's user budget is 256 MB, plus 29, 77 or 109 MB with the SFO's `ATTRIBUTE2` expansion modes.

**GC pauses** (non-incremental, world-stopped time measured in the platform layer):

| Live heap | Full collection |
|---|---:|
| 0.70 MB | 1.2 ms |
| 1.72 MB | 4.3 ms |
| 5.8 MB | 18.9 ms |
| 17.3 MB (the test's graph, 262,143 nodes) | 34.5 ms |
| 22.0 MB | 75.2 ms |

That is about 3.4 ms per MB of live data on large heaps.
- Suspending the other threads and reading their registers takes 0.02–0.05 ms with one or two threads. With six allocating threads it took up to 15 ms, because the emulator waits for each guest thread to reach a stop point; the console's cost is unknown.
- During the 93 MB churn with 17 MB live, the worst single allocation (the GC pause it triggered) was 38.5 ms non-incremental and 5.8 ms incremental, which needed 36 collections instead of 5.
- With a second mutator thread and a small heap, a forced collection averaged 0.75 ms.
- The four-thread stress made 245 collections in 3 s; the longest stop was 17 ms.

**Exceptions:** a throw caught in the same frame costs 16.8 µs, and one that unwinds 10 frames with finally blocks costs 87 µs. Both are libgcc's EHABI unwinding of C++ exceptions.

**Calls and allocation:**
- interface call: 11 ns;
- generic virtual call with boxing and a string concat: 3.7 µs;
- Dictionary<int,int> insert or lookup: 99 ns;
- `string.Format` with two arguments: 9.6 µs;
- managed allocation of a 32-byte object: 530 ns (953 ns incremental), and an `int[64]`: 933 ns.

Natively, `GC_malloc(32)` costs 281 ns (548 ns incremental), newlib malloc+free 1384 ns, a pthread mutex lock+unlock 503 ns, and `pthread_getspecific` 178 ns; an empty loop iteration takes 1.4 ns. Boehm's fast path has no kernel call, just a byte spin lock with `ldrexb`/`strexb` and barriers (checked in the disassembly), so its emulator cost is mostly exclusive-access emulation. The managed allocation path adds IL2CPP's class and thread checks on top.

## Licensing

- Nothing from Unity's installers is in the repo. The build reads libil2cpp, bdwgc, the Baselib headers, xxHash, zlib and sparsehash from a local Unity extraction (`--unity`). It copies them to the build host (`/opt/vita3k/radical/unity-6000.0.60f1-il2cpp` on green, outside any repository) and compiles them there. The generated C++ and all build output stay under `work/` and on the build host.
- No Unity file is patched, and there are no patch files. Every change goes through a hook Unity or bdwgc provide:
  - `IL2CPP_USE_PLATFORM_CONFIG` and the `IL2CPP_USE_PLATFORM_SPECIFIC_*` switches;
  - a Baselib platform include directory;
  - bdwgc's `PLATFORM_*` and `HAVE_GET_STACK_BASE`;
  - a force-included prefix header;
  - linker `--wrap` and `--defsym`;
  - include-path shims.
- Our files implement interfaces that Unity's headers declare: Baselib's C API, and libil2cpp's `os::` classes for Time, Console, Path, Cryptography, StackTrace and Image. They were written from those declarations, not copied. The test declares its own `Unity.IL2CPP.CompilerServices.Il2CppSetOptionAttribute`, with the name and enum values the converter looks for.
- Open question for the PR: a VPK built this way contains compiled Unity libil2cpp and Unity's bdwgc fork. Its use is governed by Unity's terms for IL2CPP output, which may not cover a platform and engine Unity didn't ship. Our sources can be distributed (MIT), but whether built binaries can be distributed needs a decision before any binary release. bdwgc's own licence is permissive and needs its notice kept. Builds made by users from their own Unity extraction avoid redistributing Unity code.

## On a console (2026-11-30): blocked at the first thread

Gate 1 ran on the user's PS Vita on 2026-11-30, under the shared `vita-device` lock. It was installed with vitacompanion's `install` and started with `launch RDCL00001`. `ur0:data/libshacccg.suprx` is present. It stopped before `il2cpp_init`, and the log has two lines:

```
HOST radical il2cpp-vita test host, Unity 6000.0.60f1 libil2cpp, built Nov 30 2026 10:06:59
HOST pthread_create failed
```

The host now probes thread creation before it makes the managed thread (`probe_thread_creation` in `il2cpp-vita/host/main.cpp`). It calls `__real_sceKernelCreateThread`, past the wrap, with and without the VM attribute, at 64 KiB and at 4 MiB of stack. On the console:

```
HOST thread probe: attr 0x00000000 stack 64 KiB -> 0x40010135
HOST thread probe: attr 0x00000000 stack 4096 KiB -> 0x40010137
HOST thread probe: attr 0x04000000 stack 64 KiB -> 0x8002000e
HOST thread probe: attr 0x04000000 stack 4096 KiB -> 0x8002000e
HOST pthread_create failed: 11
```

- **`SCE_KERNEL_THREAD_ATTR_VM` is refused with `SCE_KERNEL_ERROR_ILLEGAL_ATTR` (0x8002000E)** for this eboot on this console. Without the attribute, threads are created at both stack sizes.
- `__wrap_sceKernelCreateThread` (`gc/vita_platform.inc`) adds the attribute to every thread. So no thread can be created, and pthread-embedded returns EAGAIN (11). The collector's thread stop needs the attribute: `sceKernelSuspendThreadForVM` and `_sceKernelGetThreadContextForVM` only accept VM threads.
- **Vita3K doesn't check it.** That is why every emulator run passed.
- **Radical's game host has the same wrap** (`hosts/vita/game.cmake` links it). So a game such as T2D would fail the same way at its first thread. Its console run wasn't attempted.
- **Not a small fix.** Two directions, neither tried yet:
  - Find what the kernel requires of a process before it allows VM threads: a SELF attribute, a program authority ID, or a process parameter. VitaAutotests' `forvm_attr_refusal` was recorded on a Vita with VM threads created, so some homebrew SELF gets them. Comparing its build (its `vita-make-fself` options and the SELF's header) with ours is the next step.
  - A thread stop that needs no VM thread. For example, a cooperative safepoint at allocation and in the thread-transition icalls, as some Boehm ports do. This is a larger change to `vita_platform.inc`.
- The probe's raw output is in `work/console-runs/gate1-2/log.txt` of the run's worktree, outside the repo. The probe stays in the host, so the next console run logs the same lines.

## Risks and blockers

**Blocked on a console: VM threads are refused** (above). These are open as well:
- **Untested on a console beyond that.** The ForVM calls are evidenced for homebrew by VitaAutotests (above). Green's Vita3K is the 2026-11-20 build, from before Vita3K's ForVM and wait fixes of 2026-11-24..26; it wasn't updated tonight, because other sessions use the shared image. These remain unchecked on hardware:
  - our register-block layout (taken from Vita3K's);
  - real suspension latency;
  - the GC timings.

  The first console run should be this VPK as it is; it writes the same log.
- **The GC heap only grows**, and Boehm's defaults let it reach about 2x the live data; a game needs a cap. Returning memory (`USE_MUNMAP` with memory-block unmapping) is possible but not done.
- **Allocation goes through the GC lock** (a spin lock). Boehm's `THREAD_LOCAL_ALLOC` would take it off the fast path; Unity doesn't enable it, and we haven't tried it.
- **TLS is pthread-embedded's** (a list walk per lookup), which libil2cpp's thread lookups use. A faster `ThreadLocalValue` on the kernel's TLS slots (`sceKernelGetTLSAddr`) is a likely win.
- **Not wired yet:** sockets (`IL2CPP_SUPPORT_SOCKETS 0`), time zones (UTC only), and `Environment` details. The SceNet import stub is linked through the class libraries' PAL, but nothing calls it.
- vita-elf-create needs room after the text segment for the SCE module data; `--defsym __sce_headroom=0x10000` keeps 64 KB free there. Without it, a link fails at random code sizes.

## What only a console can show

Vita3K implements these kernel calls itself, so passing on it says nothing about the following. Each needs a console run of this VPK (the first item of Next):
- **Permissions.** Answered for our current eboot on 2026-11-30: creating a `SCE_KERNEL_THREAD_ATTR_VM` thread fails with 0x8002000E (above). VitaAutotests shows that some homebrew SELF can create one; what ours lacks is still unknown.
- **The register blocks.** Their layout and sizes (taken from Vita3K's implementation): a wrong size fails the read, which now aborts the collector rather than skipping registers.
- **Register coherence for a thread asleep in a kernel wait** (`sceKernelWaitSema`, LwMutex, a delay). The context the kernel returns for a thread suspended inside a syscall has to hold its user registers as they were at the syscall: callee-saved r4–r11, sp and lr, and the VFP registers the syscall didn't save. A live pointer only in such a register would otherwise be missed.
- **Cross-core visibility after a suspend.** The collector may run on a different core from the thread it stops. After `sceKernelSuspendThreadForVM` returns, every store the stopped thread made has to be visible to the collector before it scans that thread's stack and objects. This needs the kernel to drain the thread's core (a barrier, or the context switch itself) before the call returns. Vita3K's threads share one host memory and can't show this.
- **Latency and timings.** The real cost of a suspend on a running thread (Vita3K needed up to 15 ms with six busy threads), and the console's GC, exception and allocation timings.

## Next

1. Get VM threads on the console (above, "On a console"), or stop threads without them; then rerun gate 1 there and compare it with these numbers.
2. Update green's Vita3K image when no session needs it (it is the 2026-11-20 build, before Vita3K's ForVM and wait fixes of 2026-11-24..26), and rerun.
3. The same pipeline for a game's recovered IL: its code size with `-O2`/`-Os` per assembly, its live heap, and a GC heap cap.
4. A faster TLS and Boehm thread-local allocation, measured on the console.

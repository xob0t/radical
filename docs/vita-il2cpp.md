# Vita gate 1: Unity 6 IL2CPP on vitasdk

The question: can Unity 6000.0.60f1's IL2CPP output, with its libil2cpp runtime and Boehm GC, run on the PS Vita when built with the open vitasdk toolchain against our own Baselib and OS layer, and what does it cost?

Status (2026-11-29): it does, on Vita3K. A C# test program covering the runtime features a Unity game leans on compiles, links and runs to the end, and all 116 checks pass with both the non-incremental and the incremental GC. After the thread stack fix below, all 8 consecutive runs (5 non-incremental, 3 incremental) were clean, and after the review fixes 5 more (3 and 2). Thread stop for the GC uses the kernel's VM thread-suspend calls, and holds up under a four-thread allocation stress with thread churn (245 collections in 3 s, each started on whichever thread ran out of heap).

On a PS Vita (2026-11-30) it passes too: 121/121 in all 7 runs (4 non-incremental, 3 incremental), and in 6 more with the core fence (3 and 3). Three things had to change ("On a console" below):
- The eboot is safe, not UNSAFE. The kernel refuses VM threads to an UNSAFE eboot.
- The GC reads registers through libkernel's `sceKernelGetThreadContextForVM`, not the syscall.
- After stopping the world, the GC runs a barrier on every core (the core fence), so the stores a thread made before it was stopped are visible to the collector. It doesn't rely on the kernel's suspend path for that.

## What is where

| Path | What |
|---|---|
| `tests/vita-il2cpp/VitaTest.cs` | The test program (our code). |
| `tools/vita-il2cpp/convert.py` | Windows: Roslyn, then UnityLinker, then `il2cpp.exe --convert-to-cpp`, all from the Unity extraction. Writes `work/vita-il2cpp/{managed,linked,cpp,data}`. |
| `tools/vita-il2cpp/build.sh` | Copies sources to green and builds the VPK in the `vitasdk/vitasdk` image. `--variant NAME -- <cmake args>` builds side variants. |
| `tools/vita-il2cpp/emu.sh` | Runs the VPK headless on green's Vita3K instance 40 and fetches the logs. Every mode takes the `vita3k-40` lock and holds it through cleanup (a trap stops our containers); it refuses an instance another session owns. `--gdb '<cmd>'` attaches the guest debugger, `--hostgdb` runs Vita3K itself under host gdb (via `emu_hostgdb_remote.sh`), `--scenario NAME` runs a fault scenario that must abort. |
| `tools/vita-il2cpp/size_report.py` | Bytes per section and origin, from the linker map. |
| `tools/vita-il2cpp/vmprobe/` | A small VPK, built safe and UNSAFE, that checks VM threads on a console: creation, suspend, the context read and every register in it, memory ordering across cores with and without the GC's core fence, timings, and the folders the eboot can open ("On a console"). `build.sh` builds it on green, and `run.sh` runs it on a console inside the console's lock. |
| `tools/vita-il2cpp/console.py` | Thin CLI over `tools/vita-console/device.py` for vitacompanion's FTP and command servers: install a VPK, launch it, and fetch its log. Takes `--host <ip>` explicitly and enforces the console allowlist and live lock receipt. |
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
- **Crash-safe file replacement (`il2cpp-vita/os/Vita/FilePaths.cpp`, `FileReplace.h`).** Regular-file replacement moves an existing destination to `<dest>.radical-replace` before renaming the source into place, restoring the backup on failure or on the next lookup after a crash. Final path components ending in `.radical-replace` or `.radical-replace.prev` are reserved for internal use (`EINVAL` in `rename`, `open(..., O_CREAT)`, and `unlink`). Directory renames—including renaming a directory between two case spellings—are passed straight to the filesystem (`sceIoRename`) with no probe or backup.
- **Our Baselib** (`il2cpp-vita/baselib`) is the platform header set Baselib asks for, plus about 50 functions on sceKernel, newlib and pthread-embedded. The link errors listed which ones. They cover the timer, system semaphores (kernel semaphores), threads and TLS (pthreads), memory (newlib) and errors. Dynamic libraries always fail, because P/Invoke `__Internal` links directly. The Vita has no futex, so Baselib's own semaphore-based locks, events and condition variables are used (`PLATFORM_HAS_NATIVE_FUTEX 0`). Every kernel result is classified as the header's contract says:
  - **Semaphores.** Acquire accepts only a taken token. Timed waits run against a 64-bit monotonic deadline in chunks of at most a second, and only `WAIT_TIMEOUT` is retried. Try-acquire treats `SEMA_ZERO` as empty. Release saturates at the maximum: on `SEMA_OVF` it signals what still fits. Any other result aborts with the kernel's code.
  - **Thread join** waits for a per-thread completion semaphore against the deadline. It reports `Timeout`, `ThreadCannotJoinSelf` or a failed `pthread_join` through ErrorState, and frees the wrapper only after a successful join.
  - **Heap.** Allocation failures and invalid alignments abort, as the header specifies, and aligned realloc frees the old block only after the new one holds the data.
  - **Pages.** Size, count and alignment are validated, with overflow checked before multiplying or narrowing. Only ReadWrite pages can be honoured, because kernel memory for user code is committed and can't be protected. Reserved, NoAccess, ReadOnly and the executable states raise UnsupportedPageState. Allocations are recorded, so SetPageState and ReleasePages can report a bad range. libil2cpp itself doesn't use page allocation.
  - **TLS.** A failed `pthread_setspecific` aborts.
- **Toolchain: `vitasdk/vitasdk` (GCC 15.2, C++17) on green, Thumb-2, hard float, default `-O2`.** The `atamanenko/vitasdk-softfp` image rubinite uses has GCC 10.3 and the soft-float ABI for Android .so loading, which we don't need. The Unity code is built with the flags Unity's own GNU toolchain uses: `-fno-strict-overflow -fwrapv -ffp-contract=off -fno-strict-aliasing -fexceptions`. Without wrapping signed overflow, GCC miscompiles C#'s wrapping arithmetic: an unchecked 64-bit multiply returned 0x7FFFFFFFFFFFFFFF, and `double.Parse("2.5")` gave 1.5.
- **Short enums stay.** vitasdk, its newlib and its libstdc++ all use variable-size enums (`Tag_ABI_enum_size: small`). Baselib asserts that every enum is 4 bytes, to protect the ABI of its prebuilt binaries. Our Baselib is built from source with the same flags as everything that calls it, so the force-included `config/radical-prefix.h` redefines that assertion's macro. No managed-mirror struct in libil2cpp has an enum-typed field; IL2CPP emits managed enums as fixed-width integers.
- **Boehm: Unity's single-file build plus our platform layer, as one translation unit** (`il2cpp-vita/gc/vita_gc.c` includes Unity's `extra/gc.c`, then `vita_platform.inc`). bdwgc configures itself as NOSYS ARM32 with `GC_PTHREADS` over pthread-embedded, with Unity's defines from Unity.IL2CPP.Bee.BuildLogic. bdwgc's own hooks select our pieces: `PLATFORM_STOP_WORLD`, `PLATFORM_GETMEM`, `PLATFORM_GC_REG_STORAGE_SIZE` and `HAVE_GET_STACK_BASE`. Atomics use GCC's builtins (`GC_BUILTIN_ATOMIC`). Its `sys/mman.h` include is satisfied by an empty shim.
- **GC thread stop: the kernel's VM suspend.** The calls are `sceKernelSuspendThreadForVM`, libkernel's `sceKernelGetThreadContextForVM` and `sceKernelResumeThreadForVM`, the ones PlayStation Mobile's Mono runtime stopped threads with. They only act on threads created with `SCE_KERNEL_THREAD_ATTR_VM` (0x04000000). The link wraps `sceKernelCreateThread` to add that attribute to every thread, pthread-embedded's included. A console refuses that attribute to an UNSAFE eboot, so every VPK that links the GC is built safe. The collector holds the allocation lock and suspends every other registered thread. For each one it takes a complete snapshot in one context read, core registers (r0–r12, sp, lr) and VFP registers (d0–d31) together, and checks sp against the stack bounds recorded when the thread registered (a `--wrap` of `GC_register_my_thread`, and `GC_stop_init` for the initial thread). It then scans each stack from the saved sp to its cold end plus the saved registers, and resumes the threads. The snapshot lives in the thread's own `GC_Thread_Rep` (`PLATFORM_GC_REG_STORAGE_SIZE`), so there is no thread limit. A collection never marks from a partial root set. If a suspend, context read or sp check fails, every thread stopped so far is resumed and the stop is retried after 1 ms. After four failed attempts the collector aborts, naming the thread and the kernel's code. The dirty-bit lock is held while threads are suspended, as upstream does. pthread-embedded's `pthread_t` points at its thread record, whose first field is the SceUID; `GC_stop_init` checks this. Other options were considered:
  - one mutator thread only: it breaks `Thread` and the finalizer thread, and games use threads;
  - cooperative safepoints: IL2CPP emits none, so this would need converter changes;
  - `sceKernelSendSignal`: it is not asynchronous, it only wakes `sceKernelWaitSignal`.

  Evidence that the VM calls work for homebrew on a console: Vita3K's console test suite ([VitaAutotests](https://github.com/Vita3K/VitaAutotests), `tests/kernel/forvm_attr_refusal.c` and its `.expected`, recorded on a Vita) creates threads with and without the attribute. The VM suspend stops the ones with it (status 0x100, no progress over 250 ms) and refuses the others with 0x80020008. Its VPK is built safe, and our own probe confirmed on the console that this is what matters ("On a console").
- **The GC heap is kernel memory blocks, not newlib's heap.** A mutator can be stopped while it holds newlib's malloc lock, and a collector that needs memory while the world is stopped must not wait for that lock. `GET_MEM` is always called under the allocation lock. It carves small requests from 4 MB `USER_RW` blocks and gives a request of 4 MB or more a block of its own. newlib's heap is 32 MB, for libil2cpp's own allocations (`RADICAL_NEWLIB_HEAP_MB`).
- **Thread stacks: IL2CPP's 1 MB, and never under 64 KB.** libil2cpp passes its stack size (.NET's 1 MB) to pthread only with `IL2CPP_ENABLE_PLATFORM_THREAD_STACKSIZE`, which only iOS sets. Linux gets by without it on glibc's 8 MB default, but pthread-embedded's default is 4 KB, so every IL2CPP thread got a 4 KB stack. Boehm's `GC_clear_stack` scrubs 8 KB below sp in any thread that allocates, and on Vita3K each overflow landed in the next memory block, another thread's kernel TLS. That intermittently made `sceKernelLockLwMutex` fail with CAN_NOT_WAIT (TLS word 5 is the "no wait" flag), so newlib's heap lock failed and malloc returned NULL. The visible results were stalls, or a NULL `memcpy` that crashed the emulator: 13 of 26 Vita3K runs failed this way before the fix. Our config now sets the switch, our Baselib threads default to 1 MB, and the `sceKernelCreateThread` wrap raises any stack below 64 KB. Found with Vita3K under host gdb (`emu.sh --hostgdb`) and a watchdog that every collection still runs: it checks TLS word 5 of each stopped thread and logs a non-zero value. Here that value was a `GC_clear_stack_inner` frame.
- **Managed code runs on a pthread with a 4 MB stack**, started from `main`. The kernel main thread's stack is small and fixed, and the thread must be created after the `sceKernelCreateThread` wrap is in place. Its stack top becomes Boehm's `GC_stackbottom`.
- **GC mode: both are built and tested.** Gate 1's test builds non-incremental by default, and incremental with `-DRADICAL_GC_INCREMENTAL=ON` (`IL2CPP_ENABLE_WRITE_BARRIERS`, and `RADICAL_GC_TIME_SLICE_MS`, default 3: Unity's default). Unity's bdwgc always defines `MANUAL_VDB`, and IL2CPP's write barriers feed it; no mprotect is involved. il2cpp.exe emits the barrier calls in every conversion (`Il2CppCodeGenWriteBarrier`), and they compile to nothing without the define, so the mode is a C++ build setting alone. A game's VPK is incremental unless its pack says otherwise ([vita-game.md](vita-game.md), "The GC": on the console it took T2D's longest stop from 85 to 20 ms).
- **Divide by zero**: IL2CPP emits no check unless a method asks (`Il2CppSetOption(DivideByZeroChecks)`), the same as Unity's own builds. Unchecked, `10 / 0` gives 2147483647 here. The test checks both cases.
- **C# arithmetic in the emitted C++** (checked in the generated code and tested at run time):
  - IL2CPP masks every shift count itself (`& 31`, `& 63`), so shifts have no C++ undefined behaviour, and `-fwrapv` covers wrapping `+ - *`.
  - Three deviations from ECMA-335 come from il2cpp.exe's output, not our build, and are the same on every IL2CPP platform. The test pins them, so a compiler or flag change shows up:
    - `int.MinValue / -1` gives int.MinValue (libgcc's `__aeabi_idiv`) instead of throwing, even with `DivideByZeroChecks`, which only checks for zero.
    - A checked `double` to `int` conversion is emitted as `if (v > 2147483647.0) throw OverflowException`, then the unchecked cast. There is no lower bound (`checked((int)-1e20)` gives int.MinValue), NaN passes (giving 0), and 2147483647.9 throws although ECMA truncates first.
    - Unchecked out-of-range conversions are unspecified in C#. Here they saturate (ARM `vcvt`), IL2CPP maps +inf to int.MinValue, and a 64-bit conversion of 1e30 gives -1 (libgcc `__aeabi_d2lz`). x64 builds give 0x80000000 and 0x8000000000000000 instead.
- **Vita3K runs use `vita3k-headless-rw`**, the vita3k-debug skill's image that reports files writable. Stock Vita3K reports every file read-only, and IL2CPP's `File.Delete` then throws. The VPK is unpacked straight into `ux0/app/RDCL00001`, not installed through a Vita3K session, so instances other sessions are running are not disturbed.

## Measurements

All timings in this section are Vita3K on green (dynarmic JIT on an x86 server), not console numbers. The console's are in "On a console" below: 4–8x slower for computation. Vita3K implements kernel calls in the emulator, which costs about 150 ns per call (`sceKernelGetThreadId` measures 158 ns), and its exclusive loads and stores are slow too. So lock- and syscall-heavy paths look worse than they will on hardware, and pure computation probably looks better.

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

## On a console (2026-11-30)

### The first run: VM threads refused

Gate 1's first console run (radical#29, on the console at 192.168.1.151) stopped before `il2cpp_init`. The host's probe showed that the kernel refused `SCE_KERNEL_THREAD_ATTR_VM` with `SCE_KERNEL_ERROR_ILLEGAL_ATTR` (0x8002000E), at both 64 KiB and 4 MiB of stack. Without the attribute, threads were created. The GC's `__wrap_sceKernelCreateThread` adds the attribute to every thread, so no thread could be created, and `pthread_create` returned EAGAIN. Vita3K doesn't check the attribute, which is why every emulator run had passed.

### What the kernel wants: a safe eboot

VitaAutotests creates VM threads on a Vita (`forvm_attr_refusal`). Its VPK differs from ours in one way that matters: `vita_create_self` without `UNSAFE`, so vita-make-fself gets `-s` and writes authid 0x2F00000000000002 ("safe homebrew"). Ours were all built `UNSAFE` (authid 0x2F00000000000001), which HENkaku gives extended permissions. Both builds use the same SDK, the default SFO and no VM-mode setup call.

`tools/vita-il2cpp/vmprobe` separates the hypotheses. It is one source built twice, safe and UNSAFE, and was run on a PS Vita (192.168.1.139, under `~/.t3/vita-device.lock`). There are two consoles on this network: .139 is shared by the ports and taken with `~/.t3/vita-device.lock`, and .151 is Mother Russia Bleeds' own, with `~/.t3/vita-device-151.lock` (rubinite-vita `docs/vita.md`, "Locks"; the port's `docs/vita.md`). Every run below is on .139; the UNSAFE probe's refusal there is the one #29 saw on .151.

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

So the refusal comes from the UNSAFE authid, not from the stack, CPU mask, priority, SDK version or SFO. A safe eboot still gets what Radical uses: the Cg compiler module, and its own and the game's data folders. All three VPKs are now safe:
- gate 1's test (`il2cpp-vita/CMakeLists.txt`);
- the game (`hosts/vita/game.cmake`);
- the engine probes (`hosts/vita/vita.cmake`).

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

The GC scans r0–r12, lr and d0–d31 from the context read, not just the callee-saved ones. The probe's second version (`tools/vita-il2cpp/vmprobe`, run twice on .139) checks every one of them. Each test prints `RESULT <test>: PASS`, `FAIL` or `INCOMPLETE`, with the samples it completed and the cores the threads ran on. A test that completed fewer samples than planned, or whose collector didn't run on the core it was pinned to, is INCOMPLETE, not PASS.
- **Interrupted asynchronously** (`regs`): the thread seeds r0–r12 and d0–d31 with known values, then spins on `ldr pc, [sp]`, a loop that writes no register. The collector, pinned to another core, suspends it after a random delay. 5,000 rounds for each of the three mutator cores, with and without a higher-priority thread on the same core that overwrites d0–d31, so the kernel must switch VFP state under the thread. Both runs: every register and sp right in all 30,000 samples. A preempted thread's registers are all its own.
- **Blocked in `sceKernelWaitSema`** (`wait`, 10 times on each core): r4–r11, d8–d15 and sp are the thread's. r12, d0–d7 and d16–d31 are not: the kernel returns r12 = 0xC43 and `0x7ff8dead7f80dead` in those VFP registers, in every sample. This is the d16 mismatch VitaAutotests saw. Those registers are caller-saved (AAPCS), so they hold nothing live across a call: a value the thread still needs after the call is in a callee-saved register or on its stack, and both are scanned.

So scanning all of them is sound. A preempted thread's registers are all exact. In a thread blocked in a call, the caller-saved ones are dead, and the kernel's filler values aren't heap addresses, so they keep nothing alive.

### Memory ordering across cores

The collector suspends a thread that runs on another core, then reads its stack and the heap from its own core. ARMv7 makes a store visible to another core in order only after a barrier on the core that made it. The question is whether the kernel's suspend path runs such a barrier before the suspend returns. The kernel's code isn't ours to read, so this is measured, and the GC makes its own barrier anyway.

**Measured** (`order` in the probe). The mutator, pinned to core A, runs a loop with no barrier: r7 = r4 + 1, eight stores to eight other cache lines to fill the store buffer, then r7 to a stack slot, r7 to a heap word, and finally r4 = r7. The collector, pinned to core B, suspends it after a random delay and reads both words at once, before the context read. From the stopped pc it knows what each word must hold: r4, or r7 once that store has executed. 100,000 rounds for each of the six ordered core pairs, so 600,000 per run, two runs. About 23% of the samples stopped between the stores, where a stale value would show. Neither run found a word older than the registers said, or newer, or changing while the thread was suspended. On this console, a successful `sceKernelSuspendThreadForVM` returns only after the target's earlier stores are visible to the caller.

**Why the GC adds its own release anyway.** That is the kernel's behaviour, not its contract. Suspending a running thread on another core takes an interrupt to that core and a context switch there. The register test shows the saved context always arrives intact, so the kernel orders its own hand-off. Whether that ordering also covers the thread's earlier stores depends on code we can't read. A collector-side `dmb` doesn't fix it: the barrier has to run on the core that made the stores.

**The fence** (`il2cpp-vita/gc/vita_core_fence.h`). One helper thread is pinned to each user core (0–2) at the highest user priority, outside the GC. After every thread is suspended and read, `GC_stop_world` wakes all three. Each runs `dmb ish` on its core and then bumps its counter. The collector waits for the three counters to move and runs its own `dmb ish`. A store made on core c before the stop comes before that core's helper barrier in program order. That barrier orders it before the helper's counter store, and the collector's barrier after reading the counter orders it before the scan. This is message passing with a barrier on each side, which ARMv7 guarantees, and a DMB is cumulative, so it also covers stores that core c only observed. A thread stopped on the collector's own core is covered by the collector's barrier. The helpers are never suspended. If one doesn't answer within 2 s, the collector aborts rather than scan a possibly stale stack.

What it costs, from the probe (`order fenced` and `order fence only`, 60,000 rounds each in the second run): 100 µs on average, at most 0.9 ms. While the fence runs, the mutator resumes storing within 6.7 ms at worst; without it, within 4.4 ms at worst. The first run's fenced test twice found a mutator on core 2 that hadn't stored again 200 ms after its resume (it had run again within the next second). The second run, which logs the threads' scheduler state if that happens, saw no stall in 120,000 fenced rounds. The GC doesn't wait for a resumed thread to run, so a stall like that would delay the thread, not the collection. In gate 1 on the console the fence costs about 0.11 ms per stop: 38–42 ms per non-incremental run and 431–457 ms per incremental run, about 1.7% of the test's time.

The wrap now prints a line naming the cause if the kernel refuses the attribute (`vita_platform: the kernel refuses SCE_KERNEL_THREAD_ATTR_VM ...`), and the gate 1 host logs `HOST the kernel refuses VM threads: is this eboot UNSAFE?` after its probe.

### Gate 1 on the console

The same VPK as on Vita3K, built safe. It was installed with vitacompanion's `install`, started with `launch RDCL00001`, and its log fetched over FTP (`tools/vita-il2cpp/console.py`):
- non-incremental: 4 runs, 121/121 each, exit 0;
- incremental: 3 runs, 121/121 each.

With the core fence (above), again on .139: 3 non-incremental and 3 incremental runs, 121/121 each, exit 0. Vita3K: 121/121 in both modes. The table below is from the runs without the fence. The fence adds about 0.11 ms to each stop.

The app sets no clocks, so these are the console's defaults for an app. Logs: `work/console-runs/{noninc-a-1,noninc-b-1..3,inc-1..3}/log.txt` of the run's worktree.

| | console, non-incremental (4 runs) | console, incremental (3 runs) | Vita3K, non-incremental | Vita3K, incremental |
|---|---:|---:|---:|---:|
| whole test | 20.6–26.3 s | 25.8–27.4 s | 10.1 s | 11.5 s |
| `il2cpp_init` | 197–202 ms | 202–207 ms | 129 ms | 128 ms |
| full collection, 0.74 MB live | 6.0–6.2 ms | 5.9–6.0 ms | 1.4 ms | 1.4 ms |
| full collection, 22 MB live | 283–284 ms | 279 ms | 76 ms | 70 ms |
| per MB live, large heaps | 12.9 ms | 12.8 ms | 3.5 ms | 3.2 ms |
| collection with the 262,143-node graph live (17 MB) | 145–148 ms | 144–145 ms | 38 ms | 35 ms |
| worst allocation during the 93 MB churn | 156–158 ms | 22 ms | 45 ms | 5.4 ms |
| forced collection with a second mutator, avg / max | 4.0–4.4 / 11.4 ms | 8.6–9.2 / 21 ms | 0.85 / 2.2 ms | 1.7 / 16 ms |
| four-thread stress: collections in 3 s, longest stop | 243–266, 9.7 ms | 520–542, 5.2 ms | 238, 16.6 ms | 349, 15.9 ms |
| suspending and reading the other threads, at most | 0.41 ms | 0.50 ms | 15.6 ms | 15.8 ms |
| managed 32 B allocation | 790 ns | 2.6 µs | 530 ns | 953 ns |
| `GC_malloc(32)` natively | 482–570 ns | 568–2195 ns | 277 ns | 580 ns |
| interface call | 69 ns | 69 ns | 8.7 ns | 9.0 ns |
| Dictionary<int,int> insert+lookup | 845 ns | 936 ns | 109 ns | 114 ns |
| `string.Format`, two arguments | 40 µs | 48 µs | 9.6 µs | 12.9 µs |
| throw and catch, same frame / 10 frames with finally | 70 / 420 µs | 76 / 405 µs | 17 / 90 µs | 21 / 99 µs |
| GC heap peak, in memory blocks of | 35.8–38.1 MB, 42.0–44.7 MB | 38.9–47.8 MB, 42.6–56.7 MB | 35.8, 44.7 MB | 47.8, 56.7 MB |

- **The console is 4–8x slower than Vita3K on green** for computation: marking costs 12.9 ms per MB live, against 3.5. Earlier sections' measurements are Vita3K's. A game with a 20 MB live heap would pause for about 280 ms in a full non-incremental collection. The incremental mode is what keeps single pauses short on the console too: 22 ms worst allocation during the churn, against 157.
- **Stopping threads is cheap on the console**: at most 0.5 ms for four allocating threads plus churn, where Vita3K needed up to 16 ms. 335–360 stops per non-incremental run (about 1,400 thread suspensions) took 53–58 ms in all, and 93–104 ms with the fence. An incremental run has about 4,000 world stops (4,084–4,244) and 6,400–6,664 thread suspensions, which took 274–284 ms in all, and 701–744 ms with the fence.
- **Kernel calls are fast**: `sceKernelGetThreadId` 43 ns (Vita3K 161 ns).
- **Code size** is the same eboot as on Vita3K: 2.98 MB eboot.bin (3.03 MB incremental), 3.40 MB VPK; `.text` 2833 KB, of which the IL2CPP output is 2381 KB and libil2cpp 257 KB (`size_report.py`).

### The engine probes on the console

The engine probe VPK (`hosts/vita/vita.cmake`, now safe) ran twice on the console (2026-11-30): first with no GXP cache, then with the cache from the first run. The console doesn't have the game's staged data (`ux0:radical-data/t2d/Data`, 2.3 GB on green), so both runs stop at the asset database, as designed. What ran before that passed:
- SceShaccCg loaded from `ur0:data/libshacccg.suprx` (SDK 3.0.0, shacc r13225);
- the GXM device (display 3 x 960x544 in CDRAM, 11.5 MiB fixed);
- the first scene's fence;
- the GXP cache check, which compiles a fragment program with the console's compiler: a truncated and a corrupt entry compiled again, and bad GXP refused by the check and by the device;
- the 32-bit index line strip.

GXM init after `main`, the GXM device with the compiler loaded, took 1.12 s on the first launch and 0.73 s on the second. The timer starts in `main`, when the process is already 0.75 s and 0.53 s old. The game's shaders, and with them the compile time against the cached load, need the staged data on the console. Logs: `work/console-runs/engine/{first,cached}.txt`.

## Risks and blockers

- **Full collections are slow on the console**: 12.9 ms per MB of live data ("On a console"). A game's live heap decides whether the non-incremental mode is usable; the incremental mode kept the worst single allocation at 22 ms in the churn test, and a game's VPK builds it by default ([vita-game.md](vita-game.md), "The GC").
- **Cross-core visibility after a suspend** was tested in isolation (`order` in `vmprobe`: 600,000 rounds x 2 runs across all six ordered core pairs, 0 stale reads), and the collector runs its own per-core `dmb ish` barrier after every stop (`vita_core_fence.h`, ~0.11 ms per stop; "Memory ordering across cores" above) rather than relying on the kernel's suspend path.
- **The GC heap only grows**, and Boehm's defaults let it reach about 2x the live data; a game needs a cap. Returning memory (`USE_MUNMAP` with memory-block unmapping) is possible but not done.
- **Allocation goes through the GC lock** (a spin lock). Boehm's `THREAD_LOCAL_ALLOC` would take it off the fast path; Unity doesn't enable it, and we haven't tried it.
- **TLS is pthread-embedded's** (a list walk per lookup), which libil2cpp's thread lookups use. A faster `ThreadLocalValue` on the kernel's TLS slots (`sceKernelGetTLSAddr`) is a likely win.
- **Not wired yet:** sockets (`IL2CPP_SUPPORT_SOCKETS 0`), time zones (UTC only), and `Environment` details. The SceNet import stub is linked through the class libraries' PAL, but nothing calls it.
- vita-elf-create needs room after the text segment for the SCE module data; `--defsym __sce_headroom=0x10000` keeps 64 KB free there. Without it, a link fails at random code sizes.

## What only a console can show

Vita3K implements these kernel calls itself, so passing on it says nothing about the following. The console runs of 2026-11-30 answered all of them ("On a console"):
- **Permissions.** VM threads need a safe eboot; an UNSAFE one gets 0x8002000E.
- **The register blocks.** Read with libkernel's `sceKernelGetThreadContextForVM`, at the sizes taken from Vita3K's implementation; the syscall form fails with 0x80022005.
- **Register coherence for a thread asleep in a kernel wait.** A thread suspended in `sceKernelWaitSema` reads back its own r4–r11, d8–d15 and sp. LwMutex waits and delays weren't probed separately.
- **Cross-core visibility after a suspend.** Measured across all six ordered core pairs (`order` in `vmprobe`: 1,200,000 rounds total, 0 stale reads), and backed by the collector's own per-core fence (`vita_core_fence.h`, ~0.11 ms per stop; "Memory ordering across cores" above).
- **Latency and timings.** A suspend takes about 16 µs and a context read 13 µs; with four allocating threads a whole stop took at most 0.5 ms. The GC, exception and allocation timings are in "On a console".

## Next

1. Update green's Vita3K image when no session needs it (it is the 2026-11-20 build, before Vita3K's ForVM and wait fixes of 2026-11-24..26), and rerun.
2. Per-assembly `-O2`/`-Os` tuning and a GC heap cap for game VPKs (T2D's recovered IL, texture pack, audio and incremental GC are now running on the console; see [vita-game.md](vita-game.md)).
3. A faster TLS and Boehm thread-local allocation, measured on the console.

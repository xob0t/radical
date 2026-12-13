"""Lint guard: the engine's Vita-reachable code locks platform::Mutex / platform::RecursiveMutex (core/mutex.h), never
the standard library's or pthread's mutexes.

On PS Vita (vitasdk), std::mutex gets a constant initializer and no destructor, so pthread_mutex_destroy is never
called, and pthread-embedded makes the mutex's kernel semaphore at its first lock without checking that it was made.
Every std::mutex that is locked and then destroyed keeps a kernel semaphore for the rest of the run; once the kernel
refuses new ones, a mutex first locked after that throws std::system_error (EINVAL) as soon as two threads meet in it.
std::recursive_mutex is the same, std::shared_mutex keeps a pthread rwlock (two mutexes and a condition variable: seven
semaphores), and std::promise / std::future share a state that holds a std::mutex.

This test scans the C/C++ sources under runtime/, hosts/vita/ and hosts/common/ (the lines that can be compiled for
the Vita) and fails on any of those types, or on a raw pthread_mutex_t / pthread_cond_t / pthread_rwlock_t / sem_t.
std::condition_variable is vita_timed_waits_test.py's (use platform::CondVar). A use that runs a bounded number of times
per run may be allowed below, with the reason.

    python -I tests/core/vita_sync_primitives_test.py <repo root>
"""

from __future__ import annotations

import importlib.util
import re
import sys
from pathlib import Path

_spec = importlib.util.spec_from_file_location("vita_timed_waits_test", Path(__file__).with_name("vita_timed_waits_test.py"))
_tw = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(_tw)

SCAN_DIRS = ("runtime", "hosts/vita", "hosts/common")

FORBIDDEN = [
    (re.compile(r"\bstd::(?:recursive_)?mutex\b"), "use platform::Mutex / platform::RecursiveMutex (core/mutex.h)"),
    (re.compile(r"\bstd::shared_(?:timed_)?mutex\b"), "a pthread rwlock that is never destroyed (core/mutex.h)"),
    (re.compile(r"\bstd::condition_variable_any\b"), "holds a std::mutex (use platform::CondVar)"),
    (re.compile(r"\bstd::(?:promise|future|shared_future|packaged_task|async)\b"),
     "the shared state holds a std::mutex (use platform::Mutex + platform::CondVar)"),
    (re.compile(r"\bpthread_(?:mutex|cond|rwlock)_t\b|\bsem_t\b"),
     "a pthread-embedded object (kernel semaphores, unchecked); use core/mutex.h, core/cond_var.h or WakeSignal"),
]

# file -> why the forbidden uses in it are acceptable. Keep it short.
ALLOWED = {
    # Measures vitasdk's std::mutex next to platform::Mutex (RADICAL_VITA_MUTEX_BENCH); wraps pthread's create calls.
    "runtime/core/kernel_objects_vita.cpp": "the mutex bench and the pthread wraps",
    # One promise pair when the audio output starts, once per run.
    "runtime/audio/audio.cpp": "audio start-up's promise/future, once per run",
}


def scan_source(rel_path: str, text: str) -> list[str]:
    if rel_path in ALLOWED:
        return []
    cleaned = _tw.strip_comments_and_strings(text)
    vita = _tw.vita_active_per_line(cleaned)
    errors = []
    for idx, (line, is_vita) in enumerate(zip(cleaned.splitlines(), vita), start=1):
        if not is_vita:
            continue
        for pat, why in FORBIDDEN:
            if pat.search(line):
                errors.append(f"{rel_path}:{idx}: {why}: {line.strip()}")
    return errors


def run_self_tests() -> None:
    cases = [
        ("runtime/foo.h", "    mutable std::mutex m_;\n", True),
        ("runtime/foo.cpp", "std::lock_guard<std::mutex> lk(m);\n", True),
        ("runtime/foo.cpp", "static std::recursive_mutex g;\n", True),
        ("runtime/foo.cpp", "std::shared_mutex rw;\n", True),
        ("runtime/foo.cpp", "std::promise<int> p;\n", True),
        ("runtime/foo.cpp", "pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;\n", True),
        ("runtime/foo.cpp", "platform::Mutex m;\nstd::lock_guard<platform::Mutex> lk(m);\n", False),
        ("runtime/foo.cpp", "// std::mutex is not used here\n", False),
        ("runtime/foo.cpp", "#ifndef __vita__\nstd::mutex m;\n#endif\n", False),
        ("runtime/foo.cpp", "#ifdef __vita__\n#else\nstd::mutex m;\n#endif\n", False),
        ("runtime/foo.cpp", "#ifdef _WIN32\nstd::mutex m;\n#endif\n", True),  # not provably PC-only
        ("runtime/core/kernel_objects_vita.cpp", "std::mutex theirs;\n", False),
    ]
    for path, src, expect_err in cases:
        errs = scan_source(path, src)
        if bool(errs) != expect_err:
            raise AssertionError(f"self-test failed for {path!r} {src!r}: expected_err={expect_err}, got={errs}")


def main(argv: list[str]) -> int:
    run_self_tests()
    root = Path(argv[1]) if len(argv) > 1 else Path(__file__).resolve().parents[2]
    files = []
    for d in SCAN_DIRS:
        base = root / d
        if base.exists():
            files += [p for p in sorted(base.rglob("*")) if p.is_file() and p.suffix in _tw.SOURCE_EXTS]
    errors = []
    for p in files:
        errors += scan_source(p.relative_to(root).as_posix(), p.read_text(encoding="utf-8", errors="replace"))
    for rel in ALLOWED:
        if not (root / rel).exists():
            errors.append(f"{rel}: allowed in vita_sync_primitives_test.py but missing (drop it from ALLOWED)")
    if errors:
        print(f"FAIL: {len(errors)} leak-prone sync primitive(s) in Vita-reachable code:")
        for e in errors:
            print(f"  {e}")
        return 1
    print(f"vita_sync_primitives: scanned {len(files)} files, 0 violations (self-tests passed)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))

"""Lint guard against Vita-broken timed waits in runtime/ and hosts/vita/.

On PS Vita (vitasdk), libstdc++'s std::condition_variable::wait_for / wait_until compute deadlines
using system_clock::now() (gettimeofday -> sceKernelLibcGettimeofday), while pthread-embedded's
pte_relmillisecs() compares against ftime() (clock_gettime(CLOCK_REALTIME) -> sceRtcGetCurrentClock).
When those clocks disagree, timed waits return ETIMEDOUT immediately in a 100%-CPU spin.

This test scans all C/C++ sources under runtime/ and hosts/vita/ and fails if any Vita-reachable
code uses std::condition_variable (outside the approved Vita-safe wrappers), std::timed_mutex,
pthread_cond_timedwait, pthread_mutex_timedlock, sem_timedwait, try_lock_for/until,
std::this_thread::sleep_until, or .wait_for()/.wait_until() on non-WakeSignal types.
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

SOURCE_EXTS = {".h", ".hpp", ".c", ".cc", ".cpp", ".inc"}

# Approved platform wrapper files where std::condition_variable / wait_for is allowed ONLY in
# non-Vita (#ifndef __vita__ / #else of #ifdef __vita__) branches.
WRAPPER_FILES = {
    "runtime/core/cond_var.h",
    "runtime/core/native_thread.h",
    "runtime/core/native_thread.cpp",
}

# Files allowed an untimed std::condition_variable wait (none: trophy_vita.cpp uses platform::CondVar now).
FROZEN_UNTIMED_CV_FILES: set[str] = set()

# Forbidden tokens everywhere in Vita-reachable code.
FORBIDDEN_PATTERNS = [
    (re.compile(r"\bstd::(?:recursive_|shared_)?timed_mutex\b"), "std::*timed_mutex (use CondVar/WakeSignal)"),
    (re.compile(r"\bpthread_cond_timedwait\b"), "pthread_cond_timedwait (broken clock mismatch on vitasdk)"),
    (re.compile(r"\bpthread_mutex_timedlock\b"), "pthread_mutex_timedlock (broken clock mismatch on vitasdk)"),
    (re.compile(r"\bsem_timedwait\b"), "sem_timedwait (broken clock mismatch on vitasdk)"),
    (re.compile(r"\.\s*try_lock_(?:for|until)\s*\("), "try_lock_for/try_lock_until (timed mutex wait)"),
    (re.compile(r"\bstd::this_thread::sleep_until\s*\("), "std::this_thread::sleep_until (wall/steady clock wait)"),
]

STD_CV_RE = re.compile(r"\bstd::condition_variable(?:_any)?\b")
# Matches obj.wait_for(, obj->wait_until(, a[i].wait_for(, foo().wait_for(, (*p).wait_until(.
METHOD_TIMED_WAIT_RE = re.compile(
    r"(?:\b([A-Za-z_][A-Za-z0-9_]*)(?:\s*\[[^\]]*\])?|(\)))\s*(?:\.|->)\s*(wait_for|wait_until)\s*\("
)
# Matches WakeSignal w, WakeSignal* w, WakeSignal *w, WakeSignal& w, WakeSignal const* w.
WAKE_SIGNAL_DECL_RE = re.compile(
    r"\bWakeSignal\b(?:\s+const)?\s*(?:[*&]\s*)*([A-Za-z_][A-Za-z0-9_]*)\b"
)


def strip_comments_and_strings(text: str) -> str:
    """Replace comments and string/char literals with spaces while preserving line numbers."""
    out: list[str] = []
    i = 0
    n = len(text)
    while i < n:
        c = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if c == "/" and nxt == "/":
            while i < n and text[i] != "\n":
                out.append(" ")
                i += 1
        elif c == "/" and nxt == "*":
            out.append("  ")
            i += 2
            while i < n:
                if text[i] == "*" and i + 1 < n and text[i + 1] == "/":
                    out.append("  ")
                    i += 2
                    break
                out.append("\n" if text[i] == "\n" else " ")
                i += 1
        elif c.isdigit() and (i == 0 or not (text[i - 1].isalnum() or text[i - 1] == "_")):
            # Consume C++ pp-number verbatim so C++14 digit separators (1'000) do not open char literals.
            out.append(c)
            i += 1
            while i < n:
                ch = text[i]
                if ch == "'" and i + 1 < n and (text[i + 1].isalnum() or text[i + 1] == "_"):
                    out.append(ch)
                    out.append(text[i + 1])
                    i += 2
                elif ch in ("e", "E", "p", "P") and i + 1 < n and text[i + 1] in ("+", "-"):
                    out.append(ch)
                    out.append(text[i + 1])
                    i += 2
                elif ch.isalnum() or ch in ("_", "."):
                    out.append(ch)
                    i += 1
                else:
                    break
        elif c == '"' and _is_raw_string_prefix(text, i):
            paren = text.find("(", i + 1)
            delim = text[i + 1:paren] if paren != -1 else None
            if delim is not None and len(delim) <= 16 and not any(ch in delim for ch in " \t\r\n\v\f\\)"):
                end_marker = ")" + delim + '"'
                end = text.find(end_marker, paren + 1)
                stop = end + len(end_marker) if end != -1 else n
                while i < stop:
                    out.append("\n" if text[i] == "\n" else " ")
                    i += 1
            else:
                out.append(" ")
                i += 1
        elif c in ('"', "'"):
            quote = c
            out.append(" ")
            i += 1
            while i < n:
                ch = text[i]
                if ch == "\\" and i + 1 < n:
                    out.append(" ")
                    out.append("\n" if text[i + 1] == "\n" else " ")
                    i += 2
                    continue
                out.append("\n" if ch == "\n" else " ")
                i += 1
                if ch == quote:
                    break
        else:
            out.append(c)
            i += 1
    return "".join(out)


def _is_raw_string_prefix(text: str, quote_pos: int) -> bool:
    """True when text[quote_pos] opens a C++11 raw string literal (R, u8R, uR, UR, LR)."""
    if quote_pos == 0 or text[quote_pos - 1] != "R":
        return False
    start = quote_pos - 1
    while start > 0 and (text[start - 1].isalnum() or text[start - 1] == "_"):
        start -= 1
    return text[start:quote_pos] in ("R", "u8R", "uR", "UR", "LR")


def vita_active_per_line(cleaned: str) -> list[bool]:
    """Track whether __vita__ can be active on each line for #ifdef/#ifndef __vita__ blocks."""
    # Stack entries: None (unrelated #if) or bool (True = __vita__ active in this branch).
    stack: list[bool | None] = []
    active: list[bool] = []
    for line in cleaned.splitlines():
        s = line.strip()
        if s.startswith("#"):
            directive = re.sub(r"^#\s*", "", s)
            if re.match(r"^(?:ifdef\s+__vita__\b|if\s+defined\s*\(?\s*__vita__\b)", directive):
                stack.append(True)
            elif re.match(r"^(?:ifndef\s+__vita__\b|if\s+!\s*defined\s*\(?\s*__vita__\b)", directive):
                stack.append(False)
            elif re.match(r"^if(?:def|ndef)?\b", directive):
                stack.append(None)
            elif re.match(r"^else\b", directive):
                if stack and stack[-1] is not None:
                    stack[-1] = not stack[-1]
            elif re.match(r"^elif\b", directive):
                if stack and stack[-1] is not None:
                    if re.search(r"defined\s*\(?\s*__vita__\b", directive):
                        stack[-1] = True
                    else:
                        stack[-1] = False
            elif re.match(r"^endif\b", directive):
                if stack:
                    stack.pop()
        is_vita = all(entry is not False for entry in stack)
        active.append(is_vita)
    return active


def scan_source(rel_path: str, text: str, known_wake_vars: set[str] | None = None) -> list[str]:
    # Comment stripping only replaces characters with spaces. Each match needs one of these literals.
    if not any(s in text for s in ("timed_mutex", "timedwait", "timedlock", "try_lock_", "sleep_until",
                                   "condition_variable", "wait_for", "wait_until")):
        return []
    cleaned = strip_comments_and_strings(text)
    vita_lines = vita_active_per_line(cleaned)
    wake_vars = set(WAKE_SIGNAL_DECL_RE.findall(cleaned))
    if known_wake_vars:
        wake_vars |= known_wake_vars

    is_wrapper = rel_path in WRAPPER_FILES
    allow_untimed_cv = rel_path in FROZEN_UNTIMED_CV_FILES
    errors: list[str] = []

    for idx, (line, is_vita) in enumerate(zip(cleaned.splitlines(), vita_lines), start=1):
        if not is_vita:
            continue

        if STD_CV_RE.search(line):
            if not allow_untimed_cv:
                why = (
                    "std::condition_variable inside Vita branch of wrapper"
                    if is_wrapper
                    else "std::condition_variable in Vita-reachable code (use platform::CondVar from core/cond_var.h)"
                )
                errors.append(f"{rel_path}:{idx}: {why}: {line.strip()}")

        for pat, desc in FORBIDDEN_PATTERNS:
            if pat.search(line):
                errors.append(f"{rel_path}:{idx}: forbidden {desc}: {line.strip()}")

        for m in METHOD_TIMED_WAIT_RE.finditer(line):
            obj, is_call, method = m.group(1), m.group(2), m.group(3)
            if obj and not is_call and obj in wake_vars:
                continue  # platform::WakeSignal::wait_for is kernel-semaphore-backed on Vita
            recv = obj if obj else "<expr>)"
            errors.append(
                f"{rel_path}:{idx}: forbidden timed wait '{recv}.{method}(...)' "
                f"(use platform::CondVar::wait_for_ms or platform::WakeSignal): {line.strip()}"
            )

    return errors


def run_self_tests() -> None:
    cases = [
        ("runtime/foo.cpp", "std::condition_variable cv;\n", True),
        ("runtime/foo.cpp", "cv_.wait_for(lk, std::chrono::milliseconds(50));\n", True),
        ("runtime/foo.cpp", "cv_.wait_until(lk, deadline);\n", True),
        ("runtime/foo.cpp", "std::timed_mutex m;\n", True),
        ("runtime/foo.cpp", "pthread_cond_timedwait(&c, &m, &ts);\n", True),
        ("runtime/foo.cpp", "std::this_thread::sleep_until(t);\n", True),
        ("runtime/core/cond_var.h", "#ifdef __vita__\ncv_.wait_for(lk, 50ms);\n#endif\n", True),
        ("runtime/core/cond_var.h", "#ifdef __vita__\n#else\nstd::condition_variable cv_;\ncv_.wait_for(lk, 50ms);\n#endif\n", False),
        ("runtime/foo.cpp", "// std::condition_variable cv_.wait_for(lk, 50ms);\n", False),
        ("runtime/foo.cpp", "WakeSignal wake_;\nwake_.wait_for(0.004);\n", False),
        ("runtime/foo.cpp", "WakeSignal* w;\nw->wait_for(0.004);\n", False),
        ("runtime/foo.cpp", "WakeSignal& w;\nw.wait_for(0.004);\n", False),
        ("runtime/foo.cpp", "foo().wait_for(lk, 50ms);\n", True),
        ("runtime/foo.cpp", "a[i].wait_for(lk, 50ms);\n", True),
        ("runtime/foo.cpp", "(*p).wait_until(lk, deadline);\n", True),
        ("runtime/foo.cpp", "#ifndef __vita__\nstd::condition_variable cv;\ncv.wait_for(lk, 50ms);\n#endif\n", False),
    ]
    for path, src, expect_err in cases:
        errs = scan_source(path, src)
        if bool(errs) != expect_err:
            raise AssertionError(f"self-test failed for {path!r}: expected_err={expect_err}, got={errs}")


DN2CPP_VITA_EXCLUDED = {
    "runtime/core/intrinsics/dn2cpp_http2_stream.cpp",
}


def check_dn2cpp_patch_text(text: str, label: str = "tools/dn2cpp-radical/dn2cpp-radical.patch") -> list[str]:
    """Parse a dn2cpp unified diff per file, scan added Vita-active lines for broken timed waits,
    and verify the Vita CondVar conversions structurally."""
    sections: dict[str, tuple[list[tuple[bool, str]], list[str]]] = {}
    cur_file: str | None = None
    in_hunk = False
    for raw in text.splitlines():
        m = re.match(r"^diff --git a/(.+?) b/(.+)$", raw)
        if m:
            cur_file = m.group(2)
            sections.setdefault(cur_file, ([], []))
            in_hunk = False
            continue
        if cur_file is None:
            continue
        if raw.startswith("@@"):
            in_hunk = True
            continue
        if not in_hunk:
            continue
        post_lines, removed_lines = sections[cur_file]
        if raw.startswith("+") and not raw.startswith("+++"):
            post_lines.append((True, raw[1:]))
        elif raw.startswith(" "):
            post_lines.append((False, raw[1:]))
        elif raw.startswith("-") and not raw.startswith("---"):
            removed_lines.append(raw[1:])

    errors: list[str] = []

    # 1. Scan added lines inside Vita-active preprocessor branches of Vita-compiled dn2cpp files.
    for path, (post_lines, _) in sections.items():
        if not path.startswith("runtime/core/") or "/platform/posix/" in path or path in DN2CPP_VITA_EXCLUDED:
            continue
        reconstructed = "\n".join(line for _, line in post_lines) + "\n"
        cleaned = strip_comments_and_strings(reconstructed)
        vita_lines = vita_active_per_line(cleaned)
        for idx, ((is_added, _), cline, is_vita) in enumerate(zip(post_lines, cleaned.splitlines(), vita_lines), start=1):
            if not is_added or not is_vita:
                continue
            if STD_CV_RE.search(cline):
                errors.append(f"{label} ({path}): added std::condition_variable in Vita-active hunk: {cline.strip()}")
            for pat, desc in FORBIDDEN_PATTERNS:
                if pat.search(cline):
                    errors.append(f"{label} ({path}): added forbidden {desc} in Vita-active hunk: {cline.strip()}")

    # 2. Structurally verify required Vita CV conversions across the patched dn2cpp files.
    def added_text(path: str) -> str:
        post_lines, _ = sections.get(path, ([], []))
        return "\n".join(line for is_add, line in post_lines if is_add)

    def removed_text(path: str) -> str:
        _, rem_lines = sections.get(path, ([], []))
        return "\n".join(rem_lines)

    wc_added = added_text("runtime/core/dn2cpp_wait_condition.h")
    if not re.search(r"\busing\s+Dn2CppBaseCondVar\s*=\s*radical::platform::CondVar\s*;", wc_added):
        errors.append(f"{label}: dn2cpp_wait_condition.h missing Dn2CppBaseCondVar = radical::platform::CondVar")
    if not re.search(r"\bclass\s+Dn2CppWaitCondition\s*:\s*public\s+Dn2CppBaseCondVar\b", wc_added):
        errors.append(f"{label}: dn2cpp_wait_condition.h missing Dn2CppWaitCondition : public Dn2CppBaseCondVar")

    tasks_added = added_text("runtime/core/dn2cpp_tasks.cpp")
    for cv_name in ("g_entry_cv", "g_cts_timer_cv", "g_pool_cv"):
        if not re.search(rf"\bDn2CppBaseCondVar\s*&\s*{cv_name}\b", tasks_added):
            errors.append(f"{label}: dn2cpp_tasks.cpp missing Dn2CppBaseCondVar conversion for {cv_name}")

    thr_removed = removed_text("runtime/core/dn2cpp_threading.cpp")
    if not re.search(r"\bstd::this_thread::sleep_until\s*\(", thr_removed):
        errors.append(f"{label}: dn2cpp_threading.cpp missing removal of std::this_thread::sleep_until")

    return errors


def check_dn2cpp_patch(root: Path) -> list[str]:
    patch_path = root / "tools" / "dn2cpp-radical" / "dn2cpp-radical.patch"
    if not patch_path.exists():
        return []
    return check_dn2cpp_patch_text(patch_path.read_text(encoding="utf-8", errors="replace"))


def run_patch_self_tests() -> None:
    good_patch = "\n".join([
        "diff --git a/runtime/core/dn2cpp_wait_condition.h b/runtime/core/dn2cpp_wait_condition.h",
        "@@ -1,2 +1,8 @@",
        "+#ifdef __vita__",
        "+#include \"core/cond_var.h\"",
        "+using Dn2CppBaseCondVar = radical::platform::CondVar;",
        "+#else",
        "+using Dn2CppBaseCondVar = std::condition_variable;",
        "+#endif",
        "+class Dn2CppWaitCondition : public Dn2CppBaseCondVar",
        "diff --git a/runtime/core/dn2cpp_tasks.cpp b/runtime/core/dn2cpp_tasks.cpp",
        "@@ -1,3 +1,3 @@",
        "+static Dn2CppBaseCondVar& g_entry_cv = dn2cpp_never_destroyed<Dn2CppBaseCondVar>();",
        "+static Dn2CppBaseCondVar& g_cts_timer_cv = dn2cpp_never_destroyed<Dn2CppBaseCondVar>();",
        "+static Dn2CppBaseCondVar& g_pool_cv = dn2cpp_never_destroyed<Dn2CppBaseCondVar>();",
        "diff --git a/runtime/core/dn2cpp_threading.cpp b/runtime/core/dn2cpp_threading.cpp",
        "@@ -1,2 +1,2 @@",
        "-        std::this_thread::sleep_until(next);",
        "+        std::this_thread::sleep_for(rem);",
    ])
    if errs := check_dn2cpp_patch_text(good_patch, "self-test-good"):
        raise AssertionError(f"patch self-test failed on valid patch: {errs}")

    bad_cv_patch = good_patch + "\n" + "\n".join([
        "diff --git a/runtime/core/dn2cpp_tasks.cpp b/runtime/core/dn2cpp_tasks.cpp",
        "@@ -10,1 +10,2 @@",
        "+static std::condition_variable g_leaked_cv;",
    ])
    if not check_dn2cpp_patch_text(bad_cv_patch, "self-test-bad-cv"):
        raise AssertionError("patch self-test failed to catch added std::condition_variable in Vita hunk")

    bad_sleep_patch = good_patch + "\n" + "\n".join([
        "diff --git a/runtime/core/dn2cpp_threading.cpp b/runtime/core/dn2cpp_threading.cpp",
        "@@ -20,1 +20,2 @@",
        "+std::this_thread::sleep_until(deadline);",
    ])
    if not check_dn2cpp_patch_text(bad_sleep_patch, "self-test-bad-sleep"):
        raise AssertionError("patch self-test failed to catch added sleep_until in Vita hunk")


VITA_CMAKE_PTHREAD_TARGETS = [
    "hosts/vita/game.cmake",
    "hosts/vita/vita.cmake",
    "tests/dn2cpp/vita_host/CMakeLists.txt",
]


def check_vita_cmake_pthread_text(rel_path: str, text: str) -> list[str]:
    """Ensure Vita executable CMake files link pthread with --whole-archive so GCC emutls stays per-thread."""
    errors: list[str] = []
    for idx, raw in enumerate(text.splitlines(), start=1):
        line = raw.split("#", 1)[0]
        if not re.search(r"\bpthread\b", line):
            continue
        if "--whole-archive" not in line:
            errors.append(
                f"{rel_path}:{idx}: Vita target links plain pthread without -Wl,--whole-archive "
                f"(breaks GCC emutls per-thread CondVar semaphores): {raw.strip()}"
            )
    return errors


def check_vita_cmake_pthread(root: Path) -> list[str]:
    errors: list[str] = []
    for rel in VITA_CMAKE_PTHREAD_TARGETS:
        p = root / rel
        if p.exists():
            errors.extend(check_vita_cmake_pthread_text(rel, p.read_text(encoding="utf-8", errors="replace")))
    return errors


def main(argv: list[str]) -> int:
    run_self_tests()
    run_patch_self_tests()
    if check_vita_cmake_pthread_text("test.cmake", "  -Wl,--whole-archive pthread -Wl,--no-whole-archive\n"):
        raise AssertionError("cmake pthread self-test rejected valid whole-archive")
    if not check_vita_cmake_pthread_text("test.cmake", "  stdc++ pthread m\n"):
        raise AssertionError("cmake pthread self-test missed plain pthread")
    root = Path(argv[1]) if len(argv) > 1 else Path(__file__).resolve().parents[2]
    scan_dirs = [root / "runtime", root / "hosts" / "vita"]

    # Collect WakeSignal member names declared in headers so .cpp files calling them are recognized.
    header_wake_vars: set[str] = set()
    all_files: list[Path] = []
    for base in scan_dirs:
        if not base.exists():
            continue
        for p in sorted(base.rglob("*")):
            if p.is_file() and p.suffix in SOURCE_EXTS:
                all_files.append(p)
                if p.suffix in {".h", ".hpp"}:
                    text = p.read_text(encoding="utf-8", errors="replace")
                    if "WakeSignal" not in text:
                        continue
                    cleaned = strip_comments_and_strings(text)
                    header_wake_vars |= set(WAKE_SIGNAL_DECL_RE.findall(cleaned))

    errors: list[str] = []
    for p in all_files:
        rel = p.relative_to(root).as_posix()
        text = p.read_text(encoding="utf-8", errors="replace")
        errors.extend(scan_source(rel, text, header_wake_vars))
    errors.extend(check_dn2cpp_patch(root))
    errors.extend(check_vita_cmake_pthread(root))

    if errors:
        print(f"FAIL: {len(errors)} Vita timed-wait violation(s) found:")
        for e in errors:
            print(f"  {e}")
        return 1

    print(f"vita_timed_waits: scanned {len(all_files)} files + dn2cpp patch, 0 violations (self-tests passed)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))

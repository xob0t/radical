"""Lint guard: the engine's Vita-reachable code locks platform::Mutex / platform::RecursiveMutex (core/mutex.h), never
the standard library's or pthread's mutexes.

On PS Vita (vitasdk), std::mutex gets a constant initializer and no destructor, so pthread_mutex_destroy is never
called, and pthread-embedded makes the mutex's kernel semaphore at its first lock without checking that it was made.
Every std::mutex that is locked and then destroyed keeps a kernel semaphore for the rest of the run; once the kernel
refuses new ones, a mutex first locked after that throws std::system_error (EINVAL) as soon as two threads meet in it.
std::recursive_mutex is the same, std::shared_mutex keeps a pthread rwlock (two mutexes and a condition variable: seven
semaphores), and std::promise / std::future share a state that holds a std::mutex.

The scan works on tokens, not text, so `std :: mutex` or a name split over lines is still `std::mutex`. It covers the
C/C++ sources under runtime/, hosts/vita/ and hosts/common/, on every line the Vita may compile: a preprocessor branch is
skipped only when its condition is false with __vita__ defined (`#ifndef __vita__`, `#if !defined(__vita__) && ...`,
`#if 0`, the `#else` of `#ifdef __vita__`); a condition it can't decide counts as compiled. It fails on those types, on a
pthread_mutex_t / pthread_cond_t / pthread_rwlock_t / sem_t object (a pointer or reference to one is fine), and on
`using namespace std;`. std::condition_variable is vita_timed_waits_test.py's (use platform::CondVar). A use that runs a
bounded number of times per run may be allowed below, by its exact statement, with the reason.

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

STD_FORBIDDEN = {
    "mutex": "use platform::Mutex (core/mutex.h)",
    "recursive_mutex": "use platform::RecursiveMutex (core/mutex.h)",
    "timed_mutex": "use platform::Mutex (core/mutex.h)",
    "recursive_timed_mutex": "use platform::RecursiveMutex (core/mutex.h)",
    "shared_mutex": "a pthread rwlock that is never destroyed (core/mutex.h)",
    "shared_timed_mutex": "a pthread rwlock that is never destroyed (core/mutex.h)",
    "condition_variable_any": "holds a std::mutex (use platform::CondVar)",
    "promise": "the shared state holds a std::mutex (use platform::Mutex + platform::CondVar)",
    "future": "the shared state holds a std::mutex (use platform::Mutex + platform::CondVar)",
    "shared_future": "the shared state holds a std::mutex (use platform::Mutex + platform::CondVar)",
    "packaged_task": "the shared state holds a std::mutex (use platform::Mutex + platform::CondVar)",
    "async": "the shared state holds a std::mutex (use platform::Mutex + platform::CondVar)",
}
PTHREAD_FORBIDDEN = {"pthread_mutex_t", "pthread_cond_t", "pthread_rwlock_t", "sem_t"}

# (file, the exact statement with white space removed) -> why it may stay. Keep it short.
ALLOWED = {
    ("runtime/audio/audio.cpp", "std::promise<std::pair<int,std::string>>rate_promise;"):
        "audio start-up's output-rate handshake, once per run",
    ("runtime/audio/audio.cpp", "std::promise<Mixer*>mixer_promise;"):
        "audio start-up's output-rate handshake, once per run",
    ("runtime/audio/audio.cpp", "std::future<std::pair<int,std::string>>rate_future=rate_promise.get_future();"):
        "audio start-up's output-rate handshake, once per run",
    ("runtime/audio/audio.cpp", "std::shared_future<Mixer*>mixer_future=mixer_promise.get_future().share();"):
        "audio start-up's output-rate handshake, once per run",
    ("runtime/core/kernel_objects_vita.cpp", "std::mutextheirs;"):
        "RADICAL_VITA_MUTEX_BENCH measures vitasdk's std::mutex next to platform::Mutex",
}

TOKEN_RE = re.compile(r"\s+|[A-Za-z_][A-Za-z0-9_]*|::|\S")


# --- the preprocessor: three-valued (True, False, None = can't tell) with __vita__ defined --------------------------

def _expr_tokens(expr: str) -> list[str]:
    return re.findall(r"[A-Za-z_][A-Za-z0-9_]*|\d+[A-Za-z0-9_]*|&&|\|\||==|!=|<=|>=|<<|>>|\S", expr)


def eval_on_vita(expr: str):
    """The value of an #if expression on the Vita: True, False, or None when it depends on something else."""
    toks = _expr_tokens(expr)
    # Ternary and comma operators bind looser than && / ||; leave them undecided (fail-closed -> compiled).
    if any(t in ("?", ":", ",") for t in toks):
        return None
    pos = 0

    def peek():
        return toks[pos] if pos < len(toks) else None

    def take():
        nonlocal pos
        pos += 1
        return toks[pos - 1]

    def primary():
        t = peek()
        if t is None:
            raise ValueError
        if t == "!":
            take()
            v = primary()
            return None if v is None else not v
        if t == "(":
            take()
            v = disjunction()
            if peek() != ")":
                raise ValueError
            take()
            return v
        if t == "defined":
            take()
            paren = peek() == "("
            if paren:
                take()
            name = take()
            if paren:
                if peek() != ")":
                    raise ValueError
                take()
            return True if name == "__vita__" else None
        take()
        if t == "__vita__":
            return True
        if re.fullmatch(r"\d+[uUlL]*", t):
            return int(re.match(r"\d+", t).group()) != 0
        return None

    def term():
        # Anything with comparison or arithmetic operators is undecided; skip over it.
        v = primary()
        while peek() is not None and peek() not in ("&&", "||", ")"):
            take()
            primary()
            v = None
        return v

    def conjunction():
        v = term()
        while peek() == "&&":
            take()
            w = term()
            v = False if (v is False or w is False) else (True if (v and w) else None)
        return v

    def disjunction():
        v = conjunction()
        while peek() == "||":
            take()
            w = conjunction()
            v = True if (v is True or w is True) else (False if (v is False and w is False) else None)
        return v

    try:
        v = disjunction()
        return v if pos == len(toks) else None
    except (ValueError, IndexError):
        return None


def vita_lines(cleaned: str) -> list[bool]:
    """Per line: whether the Vita may compile it. A branch is skipped only when it is surely not taken on the Vita."""
    # Each group: [this branch may be taken, an earlier branch was surely taken].
    stack: list[list[bool]] = []
    out = []
    for line in cleaned.splitlines():
        s = line.strip()
        m = re.match(r"#\s*(ifdef|ifndef|if|elif|else|endif)\b(.*)", s)
        if m:
            kind, rest = m.group(1), m.group(2).strip()
            if kind in ("ifdef", "ifndef", "if"):
                if kind == "ifdef":
                    v = True if rest.split()[:1] == ["__vita__"] else None
                elif kind == "ifndef":
                    v = False if rest.split()[:1] == ["__vita__"] else None
                else:
                    v = eval_on_vita(rest)
                stack.append([v is not False, v is True])
            elif kind == "elif" and stack:
                g = stack[-1]
                v = eval_on_vita(rest)
                g[0] = not g[1] and v is not False
                g[1] = g[1] or v is True
            elif kind == "else" and stack:
                g = stack[-1]
                g[0] = not g[1]
                g[1] = True
            elif kind == "endif" and stack:
                stack.pop()
            out.append(False)  # the directive itself
            continue
        out.append(all(g[0] for g in stack))
    return out


# --- the scan ----------------------------------------------------------------------------------------------------------

def statement_at(tokens, i: int) -> str:
    """The statement holding token i, white space removed: from after the last ; { or } to the next ; { or }."""
    a = i
    while a > 0 and tokens[a - 1][0] not in (";", "{", "}"):
        a -= 1
    b = i
    while b < len(tokens) and tokens[b][0] not in (";", "{", "}"):
        b += 1
    return "".join(t for t, _ in tokens[a:b + 1])


def scan_source(rel_path: str, text: str) -> list[str]:
    cleaned = _tw.strip_comments_and_strings(text)
    vita = vita_lines(cleaned)
    tokens = []  # (token, line number)
    line = 1
    for m in TOKEN_RE.finditer(cleaned):
        t = m.group()
        if t.isspace():
            line += t.count("\n")
            continue
        tokens.append((t, line))
    # Directive lines and lines the Vita never compiles are dropped before matching.
    tokens = [(t, ln) for t, ln in tokens if vita[ln - 1]]
    errors = []
    lines = text.splitlines()

    def report(i: int, ln: int, why: str):
        stmt = statement_at(tokens, i)
        if (rel_path, stmt) in ALLOWED:
            return
        src = lines[ln - 1].strip() if ln <= len(lines) else ""
        errors.append(f"{rel_path}:{ln}: {why}: {src}")

    def _is_pointer_or_ref_only_pthread(idx: int) -> bool:
        """True only when every declarator attached to this pthread_*_t type is a pointer or reference."""
        j = idx + 1
        while j < len(tokens) and tokens[j][0] in ("const", "volatile"):
            j += 1
        if j >= len(tokens) or tokens[j][0] not in ("*", "&"):
            return False
        # Inside a parameter or template list (e.g. `int f(pthread_mutex_t* a, int b)`), commas separate independent
        # parameters. Inside a `for (...)` initializer (`for (pthread_mutex_t* p = nullptr, owned; ...)`), commas
        # still share the base type.
        depth = 0
        k = idx - 1
        while k >= 0 and tokens[k][0] not in (";", "{", "}"):
            if tokens[k][0] in (")", ">"):
                depth += 1
            elif tokens[k][0] in ("(", "<"):
                if depth == 0:
                    if tokens[k][0] == "(" and k > 0 and tokens[k - 1][0] == "for":
                        break
                    return True  # inside parameter/template list
                depth -= 1
            k -= 1
        # Scan forward in this declaration for top-level commas; track nested (), [], {} initializers.
        depth = 0
        k = j + 1
        while k < len(tokens):
            tk = tokens[k][0]
            if (tk == "{" and depth == 0 and k > j + 1
                    and tokens[k - 1][0] in (")", "const", "volatile", "noexcept", "override", "final", "&", "&&")):
                break  # function body, not a declarator brace-initializer
            if tk in ("(", "[", "{"):
                depth += 1
            elif tk in (")", "]", "}"):
                if depth == 0:
                    break
                depth -= 1
            elif tk == ";" and depth == 0:
                break
            elif tk == "," and depth == 0:
                m = k + 1
                while m < len(tokens) and tokens[m][0] in ("const", "volatile"):
                    m += 1
                if m >= len(tokens) or tokens[m][0] not in ("*", "&"):
                    return False
            k += 1
        return True

    for i, (t, ln) in enumerate(tokens):
        if t == "std" and i + 2 < len(tokens) and tokens[i + 1][0] == "::" and tokens[i + 2][0] in STD_FORBIDDEN:
            report(i, ln, STD_FORBIDDEN[tokens[i + 2][0]])
        elif t in PTHREAD_FORBIDDEN:
            if not _is_pointer_or_ref_only_pthread(i):
                report(i, ln, f"a {t} object (pthread-embedded, kernel semaphores, unchecked); use core/mutex.h, "
                              "core/cond_var.h or WakeSignal")
        elif t == "using" and i + 3 < len(tokens) and tokens[i + 1][0] == "namespace":
            j = i + 2
            if j < len(tokens) and tokens[j][0] == "::":
                j += 1
            if j + 1 < len(tokens) and tokens[j][0] == "std" and tokens[j + 1][0] == ";":
                report(i, ln, "using namespace std hides std::mutex from this check")
        elif t == "namespace" and i + 4 < len(tokens) and tokens[i + 2][0] == "=":
            j = i + 3
            if j < len(tokens) and tokens[j][0] == "::":
                j += 1
            if j + 1 < len(tokens) and tokens[j][0] == "std" and tokens[j + 1][0] == ";":
                report(i, ln, "namespace alias for std hides std::mutex from this check")
    return errors


def run_self_tests() -> None:
    cases = [
        ("runtime/foo.h", "    mutable std::mutex m_;\n", True),
        ("runtime/foo.cpp", "std::lock_guard<std::mutex> lk(m);\n", True),
        ("runtime/foo.cpp", "static std::recursive_mutex g;\n", True),
        ("runtime/foo.cpp", "std::shared_mutex rw;\n", True),
        ("runtime/foo.cpp", "std::promise<int> p;\n", True),
        ("runtime/foo.cpp", "pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;\n", True),
        ("runtime/foo.cpp", "struct S { sem_t s; };\n", True),
        ("runtime/foo.cpp", "int f(pthread_mutex_t* m, pthread_cond_t& c);\n", False),
        ("runtime/foo.cpp", "platform::Mutex m;\nstd::lock_guard<platform::Mutex> lk(m);\n", False),
        ("runtime/foo.cpp", "// std::mutex is not used here\n", False),
        ("runtime/foo.cpp", "const char* s = \"std::mutex\";\n", False),
        # Spelling the name differently doesn't hide it.
        ("runtime/foo.cpp", "std :: mutex m;\n", True),
        ("runtime/foo.cpp", "std::\n    mutex m;\n", True),
        ("runtime/foo.cpp", "::std::mutex m;\n", True),
        ("runtime/foo.cpp", "std /* x */ :: recursive_mutex m;\n", True),
        ("runtime/foo.cpp", "using namespace std;\nmutex m;\n", True),
        ("runtime/foo.cpp", "using namespace ::std;\nmutex m;\n", True),
        ("runtime/foo.cpp", "namespace st = std;\nst::mutex m;\n", True),
        ("runtime/foo.cpp", "using namespace std::chrono;\n", False),
        # C++14 digit separators and C++11 raw strings don't hide later declarations or false-positive.
        ("runtime/foo.cpp", "int size = 1'000;\nstd::mutex m;\n", True),
        ("runtime/foo.cpp", 'const char* s = R"(a"b)";\nstd::mutex m;\n', True),
        ("runtime/foo.cpp", 'const char* s = R"(a" std::mutex fake; b)";\n', False),
        ("runtime/foo.cpp", "int f(pthread_mutex_t const* p, int n);\n", False),
        ("runtime/foo.cpp", "pthread_mutex_t* p, owned;\n", True),
        ("runtime/foo.cpp", "pthread_mutex_t* p{}, owned = PTHREAD_MUTEX_INITIALIZER;\n", True),
        ("runtime/foo.cpp", "for (pthread_mutex_t* p = nullptr, owned = PTHREAD_MUTEX_INITIALIZER; false;) {}\n", True),
        ("runtime/foo.cpp", "for (pthread_mutex_t* p = nullptr, *q = nullptr; false;) {}\n", False),
        ("runtime/foo.cpp", "pthread_mutex_t* get_lock() { return nullptr; }\nint x, y;\n", False),
        ("runtime/foo.cpp", "struct S { pthread_mutex_t* get_lock() const & { return nullptr; } int x, y; };\n", False),
        ("runtime/foo.cpp", "struct S { pthread_mutex_t* get_lock() volatile && { return nullptr; } int x, y; };\n", False),
        ("runtime/foo.cpp", "struct S { pthread_mutex_t* get_lock() const volatile { return nullptr; } int x, y; };\n", False),
        # Ternary #if expressions stay undecided (fail-closed -> compiled).
        ("runtime/foo.cpp", "#if 1 ? 1 : 1 && 0\nstd::mutex m;\n#endif\n", True),
        ("runtime/foo.cpp", "#if 1 ? 0 : 0 || 1\nint a;\n#else\nstd::mutex m;\n#endif\n", True),
        # Branches the Vita never compiles, and ones it may.
        ("runtime/foo.cpp", "#ifndef __vita__\nstd::mutex m;\n#endif\n", False),
        ("runtime/foo.cpp", "#ifdef __vita__\n#else\nstd::mutex m;\n#endif\n", False),
        ("runtime/foo.cpp", "#if !defined(__vita__)\nstd::mutex m;\n#endif\n", False),
        ("runtime/foo.cpp", "#if !defined(__vita__) && defined(FOO)\nstd::mutex m;\n#endif\n", False),
        ("runtime/foo.cpp", "#if 0\nstd::mutex m;\n#endif\n", False),
        ("runtime/foo.cpp", "#ifdef __vita__\nint a;\n#elif defined(_WIN32)\nstd::mutex m;\n#endif\n", False),
        ("runtime/foo.cpp", "#if defined(__vita__) || defined(FOO)\n#else\nstd::mutex m;\n#endif\n", False),
        ("runtime/foo.cpp", "#ifdef _WIN32\nstd::mutex m;\n#endif\n", True),  # not provably PC-only
        ("runtime/foo.cpp", "#if !defined(__vita__) || defined(ENABLE_FOO)\nstd::mutex m;\n#endif\n", True),
        ("runtime/foo.cpp", "#if !(defined(__vita__) && defined(FOO))\nstd::mutex m;\n#endif\n", True),
        ("runtime/foo.cpp", "#if defined(_WIN32)\nint a;\n#elif defined(__linux__)\nint b;\n#else\nstd::mutex m;\n#endif\n",
         True),
        ("runtime/foo.cpp", "#ifndef __vita__\n#if 1\n#endif\nint a;\n#else\nstd::mutex m;\n#endif\n", True),
        ("runtime/foo.cpp", "#if __vita__ + 0 > 1\nstd::mutex m;\n#endif\n", True),
        # The allowed statements, and nothing more in the same file.
        ("runtime/core/kernel_objects_vita.cpp", "    std::mutex theirs;  // vitasdk's\n", False),
        ("runtime/core/kernel_objects_vita.cpp", "    std::mutex others;\n", True),
        ("runtime/audio/audio.cpp", "        std::promise<Mixer*> mixer_promise;\n", False),
        ("runtime/audio/audio.cpp", "struct Clip { std::mutex m; };\n", True),
        ("runtime/audio/audio.cpp", "std::promise<int> other;\n", True),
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
    texts = {}
    for p in files:
        rel = p.relative_to(root).as_posix()
        texts[rel] = p.read_text(encoding="utf-8", errors="replace")
        errors += scan_source(rel, texts[rel])
    # An allowance whose statement is gone is stale: drop it.
    for (rel, stmt), _why in ALLOWED.items():
        if rel not in texts or stmt not in re.sub(r"\s+", "", _tw.strip_comments_and_strings(texts[rel])):
            errors.append(f"{rel}: allowed statement {stmt!r} not found (drop it from ALLOWED)")
    if errors:
        print(f"FAIL: {len(errors)} leak-prone sync primitive(s) in Vita-reachable code:")
        for e in errors:
            print(f"  {e}")
        return 1
    print(f"vita_sync_primitives: scanned {len(files)} files, 0 violations (self-tests passed)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))

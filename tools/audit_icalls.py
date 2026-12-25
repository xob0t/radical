"""Static Unity icall audit for Radical game ports.

Compares every Unity/Radical icall referenced by a port's generated dn2cpp C++
sources (or a plain icall list) against Radical's registered icalls for BOTH
PC and PS Vita (-D__vita__), catching missing bindings and #ifndef __vita__
parity regressions ahead of time before playtesting.

    python -I tools/audit_icalls.py --cpp-dir <port>/work/recovered-build/<arch>-dn2cpp/cpp
    python -I tools/audit_icalls.py --cpp-dir <cpp-dir> --no-physics3d --no-navmesh
    python -I tools/audit_icalls.py --cpp-dir <cpp-dir> --allowlist allow.txt --strict --json report.json
    python -I tools/audit_icalls.py --icall-list icalls.txt --no-fail-on-vita-parity

Diagnostic classes:
  Class 1 (VITA_PARITY)   Referenced icall is implemented on PC but missing on Vita
                          (e.g. excluded by #ifndef __vita__ or omitted on Vita builds).
  Class 2 (HAS_RELATED)   Referenced icall is missing on both PC and Vita, AND Radical
                          already implements the same Class::Method under a different
                          signature (e.g. Unity 6 _Injected vs Unity 2020 direct).
  Class 3 (UNIMPLEMENTED) Referenced icall has no implementation on PC or Vita
                          (split into unallowlisted vs allowlisted when --allowlist is set).

Allowlist file format (--allowlist):
  - Blank lines and `#` comments (full-line or inline after whitespace) are ignored.
  - Patterns containing glob metacharacters (*, ?, [) match via fnmatchcase.
  - Patterns ending in '.', '::', or '/' match by literal prefix.
  - Other patterns match exact full icall name or exact short name (Class::Method).

Standard library only.
"""

from __future__ import annotations

import argparse
import concurrent.futures as cf
import fnmatch
import json
import os
import re
import shutil
import subprocess
import sys
import time
from collections import defaultdict
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]

RESOLVE_NEEDLE = b'dn2cpp_radical_resolve_icall'
SCHEMA_VERSION = 1

# Mirrors CMakeLists.txt:
# - RADICAL_PHYSICS3D compiles these four bindings and defines RADICAL_PHYSICS3D.
# - NavMesh bindings (navigation.cmake) are always compiled on PC (`if(NOT VITA OR RADICAL_NAVMESH)`),
#   and compiled on Vita only when RADICAL_NAVMESH is ON.
PHYSICS3D_FILES = frozenset({
    "runtime/bindings/character_joint.cpp",
    "runtime/bindings/rigidbody.cpp",
    "runtime/bindings/physics3d.cpp",
    "runtime/bindings/physics3d_queries.cpp",
})
NAVMESH_FILES = frozenset({
    "runtime/navigation/bindings.cpp",
    "runtime/bindings/navmesh_agent.cpp",
})

_INCLUDE_OR_PRAGMA_RE = re.compile(r"^\s*#\s*(?:include|pragma)\b.*$", re.M)
_DEFINE_NAME_RE = re.compile(r"^\s*#\s*define\s+([A-Za-z_][A-Za-z0-9_]*)")
_AUDIT_TOKEN_RE = re.compile(
    r'__RADICAL_AUDIT_FILE__\("([^"]+)"\)'
    r"|__RADICAL_AUDIT_ICALL__\s*\("
    r"|\b\w*Registration\b"
)
_IDENT_RE = re.compile(r"[A-Za-z_][A-Za-z0-9_]*")
_GLOB_CHARS = frozenset("*?[")

# C string unescape table for adjacent literal parsing.
_UNESCAPE = {"n": "\n", "r": "\r", "t": "\t", "\\": "\\", '"': '"', "'": "'"}


def short_name(icall: str) -> str:
    """Returns 'Class::Method' without the '(...)' parameter list."""
    lp = icall.find("(")
    return icall[:lp] if lp != -1 else icall


def base_key(icall: str) -> tuple[str, str]:
    """Normalizes an icall to (Class, BaseMethod) stripping trailing '_Injected'."""
    sn = short_name(icall)
    if "::" not in sn:
        return (sn, "")
    cls, meth = sn.split("::", 1)
    if meth.endswith("_Injected"):
        meth = meth[: -len("_Injected")]
    return (cls, meth)


def is_implemented(icall: str, registered: dict[str, str]) -> bool:
    """Mirrors runtime/scripting/icalls.cpp & dn2cpp_radical.cpp resolution."""
    return icall in registered or short_name(icall) in registered


def registered_source(icall: str, registered: dict[str, str]) -> str:
    """Returns the source file that registered `icall`, or empty string."""
    return registered.get(icall) or registered.get(short_name(icall), "")


# ---------------------------------------------------------------------------
# Extracting referenced icalls from generated C++ or a plain list
# ---------------------------------------------------------------------------


def _scan_cpp_file(path: Path, base_dir: Path) -> list[tuple[str, str]]:
    """Fast literal bytes.find scan of a single generated .cpp/.h file.

    Matches both the shared-slot form:
      dn2cpp_radical_resolve_icall_slot(&_rad_icall_<id>, "...")
    and the legacy direct form:
      dn2cpp_radical_resolve_icall("...")
    """
    data = path.read_bytes()
    if RESOLVE_NEEDLE not in data:
        return []
    rel = path.relative_to(base_dir).as_posix()
    out: list[tuple[str, str]] = []
    pos = 0
    nlen = len(RESOLVE_NEEDLE)
    dlen = len(data)
    while True:
        idx = data.find(RESOLVE_NEEDLE, pos)
        if idx == -1:
            break
        after = idx + nlen
        if data.startswith(b'("', after):
            start = after + 2
        elif data.startswith(b"_slot(", after):
            stmt_end = data.find(b";", after + 6)
            comma = data.find(b",", after + 6, stmt_end if stmt_end != -1 else dlen)
            if comma == -1:
                pos = after + 6
                continue
            q = comma + 1
            while q < dlen and data[q] in (0x20, 0x09, 0x0D, 0x0A):
                q += 1
            if q >= dlen or data[q] != 0x22:  # '"'
                pos = comma + 1
                continue
            start = q + 1
        else:
            pos = after
            continue
        # Find closing quote, skipping escaped quotes if any.
        end = start
        while end < dlen:
            q = data.find(b'"', end)
            if q == -1:
                end = -1
                break
            # Count preceding backslashes to handle escaped quotes.
            bs = 0
            k = q - 1
            while k >= start and data[k] == 0x5C:
                bs += 1
                k -= 1
            if bs % 2 == 0:
                end = q
                break
            end = q + 1
        if end == -1:
            break
        raw = data[start:end].decode("utf-8", errors="replace")
        if "\\" in raw:
            raw = _unescape_c_string(raw)
        if raw:
            out.append((raw, rel))
        pos = end + 1
    return out


CPP_SCAN_SUFFIXES = frozenset({".cpp", ".h", ".hpp"})


def extract_cpp_icalls(cpp_dir: Path) -> tuple[dict[str, dict], int]:
    """Scans all *.cpp/*.h/*.hpp files under `cpp_dir` for dn2cpp_radical_resolve_icall("...").

    Returns (refs_by_icall, file_count), where each value is
    {"occurrences": int, "files": list[str]}.
    """
    if not cpp_dir.is_dir():
        raise ValueError(f"--cpp-dir is not a directory: {cpp_dir}")
    cpp_files = sorted(
        p for p in cpp_dir.rglob("*") if p.is_file() and p.suffix.lower() in CPP_SCAN_SUFFIXES
    )
    if not cpp_files:
        raise ValueError(f"no .cpp/.h/.hpp files found under --cpp-dir: {cpp_dir}")

    counts: dict[str, int] = defaultdict(int)
    files_map: dict[str, set[str]] = defaultdict(set)

    workers = min(4, max(1, os.cpu_count() or 1), len(cpp_files))
    if workers == 1:
        for p in cpp_files:
            for icall, rel in _scan_cpp_file(p, cpp_dir):
                counts[icall] += 1
                files_map[icall].add(rel)
    else:
        with cf.ThreadPoolExecutor(max_workers=workers) as ex:
            for hits in ex.map(lambda p: _scan_cpp_file(p, cpp_dir), cpp_files):
                for icall, rel in hits:
                    counts[icall] += 1
                    files_map[icall].add(rel)

    refs = {
        ic: {"occurrences": counts[ic], "files": sorted(files_map[ic])}
        for ic in sorted(counts)
    }
    return refs, len(cpp_files)


def extract_list_icalls(list_path: Path) -> tuple[dict[str, dict], int]:
    """Reads newline-separated icall names from a text file (supports # comments)."""
    if not list_path.is_file():
        raise ValueError(f"--icall-list file not found: {list_path}")
    counts: dict[str, int] = defaultdict(int)
    name = list_path.name
    for raw_line in list_path.read_text(encoding="utf-8").splitlines():
        line = _strip_comment(raw_line)
        if not line:
            continue
        counts[line] += 1
    refs = {ic: {"occurrences": counts[ic], "files": [name]} for ic in sorted(counts)}
    return refs, 1


def _strip_comment(line: str) -> str:
    """Strips full-line or whitespace-preceded `#` comments and outer whitespace."""
    s = line.strip()
    if not s or s.startswith("#"):
        return ""
    for i, ch in enumerate(s):
        if ch == "#" and i > 0 and s[i - 1].isspace():
            return s[:i].strip()
    return s


# ---------------------------------------------------------------------------
# Allowlist parsing & matching
# ---------------------------------------------------------------------------


def load_allowlist(path: Path) -> list[str]:
    """Loads glob/prefix/exact allowlist patterns from a text file."""
    if not path.is_file():
        raise ValueError(f"--allowlist file not found: {path}")
    patterns: list[str] = []
    for raw_line in path.read_text(encoding="utf-8").splitlines():
        pat = _strip_comment(raw_line)
        if pat:
            patterns.append(pat)
    return patterns


def matches_allowlist(icall: str, patterns: list[str]) -> bool:
    """Returns True if `icall` matches any allowlist pattern."""
    if not patterns:
        return False
    sn = short_name(icall)
    for pat in patterns:
        if any(c in pat for c in _GLOB_CHARS):
            if fnmatch.fnmatchcase(icall, pat) or fnmatch.fnmatchcase(sn, pat):
                return True
        elif pat.endswith((".", "::", "/")):
            if icall.startswith(pat):
                return True
        else:
            if icall == pat or ("(" not in pat and sn == pat):
                return True
    return False


# ---------------------------------------------------------------------------
# Discovering Radical binding sources & parsing preprocessed output
# ---------------------------------------------------------------------------


def discover_binding_files(radical_root: Path) -> list[Path]:
    """Finds all .cpp files under runtime/ that register engine icalls."""
    runtime_dir = radical_root / "runtime"
    if not runtime_dir.is_dir():
        raise ValueError(f"--radical-root has no runtime/ directory: {radical_root}")
    found: list[Path] = []
    for p in sorted(runtime_dir.rglob("*.cpp")):
        rel = p.relative_to(radical_root).as_posix()
        if rel == "runtime/scripting/icalls.cpp" or rel.startswith("runtime/dn2cpp/"):
            continue
        data = p.read_bytes()
        if b"RADICAL_ICALL" in data or b"RADICAL_DIRECT_" in data or b"Registration" in data:
            found.append(p)
    return found


def select_target_files(
    all_files: list[Path],
    radical_root: Path,
    *,
    vita: bool,
    physics3d: bool,
    navmesh: bool,
) -> list[Path]:
    """Filters discovered binding files according to CMakeLists.txt feature/target rules."""
    selected: list[Path] = []
    for p in all_files:
        rel = p.relative_to(radical_root).as_posix()
        if rel in PHYSICS3D_FILES and not physics3d:
            continue
        if rel in NAVMESH_FILES and vita and not navmesh:
            continue
        selected.append(p)
    return selected


def _unescape_c_string(s: str) -> str:
    out: list[str] = []
    i = 0
    n = len(s)
    while i < n:
        if s[i] == "\\" and i + 1 < n:
            i += 1
            out.append(_UNESCAPE.get(s[i], s[i]))
        else:
            out.append(s[i])
        i += 1
    return "".join(out)


def _parse_adjacent_strings(s: str, i: int) -> tuple[str | None, int]:
    """Parses one or more adjacent C string literals starting at index `i`."""
    n = len(s)
    parts: list[str] = []
    while i < n:
        while i < n and s[i].isspace():
            i += 1
        if i >= n or s[i] != '"':
            break
        i += 1
        buf: list[str] = []
        while i < n and s[i] != '"':
            if s[i] == "\\" and i + 1 < n:
                i += 1
                buf.append(_UNESCAPE.get(s[i], s[i]))
            else:
                buf.append(s[i])
            i += 1
        if i < n and s[i] == '"':
            i += 1
        parts.append("".join(buf))
    return ("".join(parts) if parts else None), i


def _parse_preprocessed_icalls(text: str) -> dict[str, str]:
    """Extracts {icall_name: rel_source_file} from preprocessed C++ text."""
    icalls: dict[str, str] = {}
    cur_file = ""
    n = len(text)
    for m in _AUDIT_TOKEN_RE.finditer(text):
        if m.group(1) is not None:
            cur_file = m.group(1)
            continue
        tok = m.group(0)
        i = m.end()
        if tok.startswith("__RADICAL_AUDIT_ICALL__"):
            name, _ = _parse_adjacent_strings(text, i)
            if name:
                icalls[name] = cur_file
        else:
            # Match `<Type>Registration [<...>] [<var>] ( "icall" ... )`
            while i < n and text[i].isspace():
                i += 1
            if i < n and text[i] == "<":
                depth = 0
                while i < n:
                    ch = text[i]
                    if ch == "<":
                        depth += 1
                    elif ch == ">":
                        depth -= 1
                        if depth == 0:
                            i += 1
                            break
                    i += 1
            while i < n and text[i].isspace():
                i += 1
            if i < n and (text[i].isalpha() or text[i] == "_"):
                while i < n and (text[i].isalnum() or text[i] == "_"):
                    i += 1
                while i < n and text[i].isspace():
                    i += 1
            if i < n and text[i] == "(":
                name, _ = _parse_adjacent_strings(text, i + 1)
                if name and "::" in name:
                    icalls[name] = cur_file
    return icalls


# ---------------------------------------------------------------------------
# Backend 1: C++ preprocessor (g++ / clang++ / cpp -E -P) with stripped includes
# ---------------------------------------------------------------------------


def find_cpp_preprocessor() -> str | None:
    """Finds an available C/C++ preprocessor executable on PATH."""
    for candidate in ("g++", "clang++", "cpp"):
        found = shutil.which(candidate)
        if found:
            return found
    return None


def _read_direct_header(radical_root: Path) -> str:
    direct_h = radical_root / "runtime" / "bindings" / "direct.h"
    if not direct_h.is_file():
        return ""
    text = direct_h.read_text(encoding="utf-8")
    return _INCLUDE_OR_PRAGMA_RE.sub("", text)


def _build_combined_tu(files: list[Path], radical_root: Path, direct_header_text: str) -> str:
    prelude = (
        "#define RADICAL_ICALL(icall_name, ret, fn, params) __RADICAL_AUDIT_ICALL__(icall_name)\n"
        + direct_header_text
        + "\n"
    )
    chunks = [prelude]
    for f in files:
        rel = f.relative_to(radical_root).as_posix()
        src = _INCLUDE_OR_PRAGMA_RE.sub("", f.read_text(encoding="utf-8"))
        defined = sorted(
            {
                m.group(1)
                for line in src.splitlines()
                if (m := _DEFINE_NAME_RE.match(line)) is not None
            }
        )
        chunks.append(f'__RADICAL_AUDIT_FILE__("{rel}");\n')
        chunks.append(src)
        chunks.append("\n")
        for name in defined:
            if name != "RADICAL_ICALL" and not name.startswith("RADICAL_DIRECT_"):
                chunks.append(f"#undef {name}\n")
    return "".join(chunks)


def _extract_with_cpp(
    compiler: str,
    files: list[Path],
    radical_root: Path,
    direct_header_text: str,
    defines: list[str],
    undefs: list[str],
) -> dict[str, str]:
    combined = _build_combined_tu(files, radical_root, direct_header_text)
    cmd = [compiler, "-E", "-P", "-x", "c++", "-w"]
    for u in undefs:
        cmd.append(f"-U{u}")
    for d in defines:
        cmd.append(f"-D{d}")
    cmd.append("-")
    res = subprocess.run(cmd, input=combined, text=True, capture_output=True)
    if res.returncode != 0:
        err = res.stderr.strip() or f"exit code {res.returncode}"
        raise RuntimeError(f"C++ preprocessor ({compiler}) failed: {err}")
    return _parse_preprocessed_icalls(res.stdout)


# ---------------------------------------------------------------------------
# Backend 2: Pure-Python C preprocessor fallback (zero external tools needed)
# ---------------------------------------------------------------------------


def _strip_comments_and_join_lines(src: str) -> list[str]:
    """Strips C/C++ comments (preserving string/char literals) and joins `\\` continuations."""
    # Join backslash-newline first (C phase 2 before comment stripping).
    src = src.replace("\r\n", "\n").replace("\r", "\n")
    src = re.sub(r"\\\n", "", src)

    out: list[str] = []
    i = 0
    n = len(src)
    while i < n:
        ch = src[i]
        if ch in ('"', "'"):
            q = ch
            start = i
            i += 1
            while i < n and src[i] != q:
                if src[i] == "\\" and i + 1 < n:
                    i += 2
                else:
                    i += 1
            if i < n:
                i += 1
            out.append(src[start:i])
        elif ch == "/" and i + 1 < n and src[i + 1] == "/":
            nl = src.find("\n", i + 2)
            if nl == -1:
                break
            i = nl
        elif ch == "/" and i + 1 < n and src[i + 1] == "*":
            end = src.find("*/", i + 2)
            if end == -1:
                break
            # Preserve line breaks inside block comments as spaces.
            out.append(" ")
            i = end + 2
        else:
            out.append(ch)
            i += 1
    return "".join(out).split("\n")


def _eval_if_expr(expr: str, macros: dict[str, tuple[list[str] | None, str]]) -> bool:
    """Evaluates common C preprocessor #if/#elif constant expressions."""
    expr = expr.strip()
    if not expr:
        return False

    def repl_defined_paren(m: re.Match[str]) -> str:
        return " 1 " if m.group(1) in macros else " 0 "

    def repl_defined_bare(m: re.Match[str]) -> str:
        return " 1 " if m.group(1) in macros else " 0 "

    s = re.sub(r"\bdefined\s*\(\s*([A-Za-z_][A-Za-z0-9_]*)\s*\)", repl_defined_paren, expr)
    s = re.sub(r"\bdefined\s+([A-Za-z_][A-Za-z0-9_]*)", repl_defined_bare, s)

    # Replace remaining identifiers with their object-like integer value or 0.
    def repl_ident(m: re.Match[str]) -> str:
        name = m.group(0)
        entry = macros.get(name)
        if entry is None or entry[0] is not None:
            return "0"
        val = entry[1].strip()
        if not val:
            return "1"
        return val

    s = _IDENT_RE.sub(repl_ident, s)
    # Strip C integer suffixes like 1u, 0L.
    s = re.sub(r"\b(\d+)[uUlL]+\b", r"\1", s)
    # Translate C logical operators to Python.
    s = s.replace("&&", " and ").replace("||", " or ")
    s = re.sub(r"!(?!=)", " not ", s)
    # Allow only safe expression tokens before eval.
    safe = re.sub(r"\b(?:and|or|not)\b", "", s)
    if re.search(r"[^0-9xXa-fA-F()+\-*/%<>=!&|^~\s]", safe):
        return False
    try:
        return bool(eval(s, {"__builtins__": {}}, {}))
    except Exception:
        return False


def _split_macro_args(text: str, lparen_idx: int) -> tuple[list[str], int] | None:
    """Splits a macro invocation's argument list starting at `lparen_idx` (the '(')."""
    n = len(text)
    if lparen_idx >= n or text[lparen_idx] != "(":
        return None
    args: list[str] = []
    buf: list[str] = []
    depth = 0
    i = lparen_idx + 1
    while i < n:
        ch = text[i]
        if ch in ('"', "'"):
            q = ch
            start = i
            i += 1
            while i < n and text[i] != q:
                if text[i] == "\\" and i + 1 < n:
                    i += 2
                else:
                    i += 1
            if i < n:
                i += 1
            buf.append(text[start:i])
            continue
        if ch == "(":
            depth += 1
            buf.append(ch)
        elif ch == ")":
            if depth == 0:
                arg = "".join(buf).strip()
                if args or arg:
                    args.append(arg)
                return args, i + 1
            depth -= 1
            buf.append(ch)
        elif ch == "," and depth == 0:
            args.append("".join(buf).strip())
            buf = []
        else:
            buf.append(ch)
        i += 1
    return None


def _stringify(arg: str) -> str:
    escaped = arg.replace("\\", "\\\\").replace('"', '\\"')
    return f'"{escaped}"'


def _substitute_params(body: str, params: list[str], args: list[str]) -> str:
    """Applies #param stringification, ## token pasting, and parameter substitution."""
    param_map = {p: (args[idx] if idx < len(args) else "") for idx, p in enumerate(params)}

    # Tokenize body into string/char literals, identifiers, `##`, `#`, or single chars.
    tokens: list[str] = []
    i = 0
    n = len(body)
    while i < n:
        ch = body[i]
        if ch in ('"', "'"):
            q = ch
            start = i
            i += 1
            while i < n and body[i] != q:
                if body[i] == "\\" and i + 1 < n:
                    i += 2
                else:
                    i += 1
            if i < n:
                i += 1
            tokens.append(body[start:i])
        elif ch == "#" and i + 1 < n and body[i + 1] == "#":
            tokens.append("##")
            i += 2
        elif ch.isalpha() or ch == "_":
            start = i
            i += 1
            while i < n and (body[i].isalnum() or body[i] == "_"):
                i += 1
            tokens.append(body[start:i])
        else:
            tokens.append(ch)
            i += 1

    # Pass 1: handle `# param` stringification and parameter substitution.
    sub: list[str] = []
    t = 0
    nt = len(tokens)
    while t < nt:
        tok = tokens[t]
        if tok == "#":
            k = t + 1
            while k < nt and tokens[k].isspace():
                k += 1
            if k < nt and tokens[k] in param_map:
                sub.append(_stringify(param_map[tokens[k]]))
                t = k + 1
                continue
        if tok in param_map:
            sub.append(param_map[tok])
        else:
            sub.append(tok)
        t += 1

    # Pass 2: handle `a ## b` token pasting (remove whitespace around `##`).
    pasted: list[str] = []
    t = 0
    ns = len(sub)
    while t < ns:
        if sub[t] == "##":
            while pasted and pasted[-1].isspace():
                pasted.pop()
            t += 1
            while t < ns and sub[t].isspace():
                t += 1
            if t < ns:
                if pasted:
                    pasted[-1] = pasted[-1] + sub[t]
                else:
                    pasted.append(sub[t])
                t += 1
        else:
            pasted.append(sub[t])
            t += 1
    return "".join(pasted)


def _expand_macros(
    text: str,
    macros: dict[str, tuple[list[str] | None, str]],
    active: frozenset[str] = frozenset(),
    depth: int = 0,
) -> str:
    """Expands C preprocessor macros in `text` with blue-paint recursion guards."""
    if depth > 24 or not macros:
        return text
    out: list[str] = []
    i = 0
    n = len(text)
    while i < n:
        ch = text[i]
        if ch in ('"', "'"):
            q = ch
            start = i
            i += 1
            while i < n and text[i] != q:
                if text[i] == "\\" and i + 1 < n:
                    i += 2
                else:
                    i += 1
            if i < n:
                i += 1
            out.append(text[start:i])
        elif ch.isalpha() or ch == "_":
            start = i
            i += 1
            while i < n and (text[i].isalnum() or text[i] == "_"):
                i += 1
            ident = text[start:i]
            entry = macros.get(ident)
            if entry is None or ident in active:
                out.append(ident)
                continue
            params, body = entry
            if params is None:
                expanded = _expand_macros(body, macros, active | {ident}, depth + 1)
                out.append(expanded)
            else:
                # Skip whitespace before checking for '('.
                j = i
                while j < n and text[j].isspace():
                    j += 1
                if j >= n or text[j] != "(":
                    out.append(ident)
                    continue
                parsed = _split_macro_args(text, j)
                if parsed is None:
                    out.append(ident)
                    continue
                raw_args, end_idx = parsed
                # Standard C: arguments not subject to # or ## are expanded; expanding
                # after substitution handles nested macros cleanly here.
                substituted = _substitute_params(body, params, raw_args)
                expanded = _expand_macros(substituted, macros, active | {ident}, depth + 1)
                out.append(expanded)
                i = end_idx
        else:
            out.append(ch)
            i += 1
    return "".join(out)


def _paren_balance(line: str) -> int:
    """Returns net '(' minus ')' outside string/char literals."""
    bal = 0
    i = 0
    n = len(line)
    while i < n:
        ch = line[i]
        if ch in ('"', "'"):
            q = ch
            i += 1
            while i < n and line[i] != q:
                if line[i] == "\\" and i + 1 < n:
                    i += 2
                else:
                    i += 1
            i += 1
            continue
        if ch == "(":
            bal += 1
        elif ch == ")":
            bal -= 1
        i += 1
    return bal


def _parse_define(rest: str) -> tuple[str, list[str] | None, str] | None:
    """Parses the part of a `#define` directive after `#define`."""
    rest = rest.lstrip()
    m = _IDENT_RE.match(rest)
    if not m:
        return None
    name = m.group(0)
    idx = m.end()
    if idx < len(rest) and rest[idx] == "(":
        close = rest.find(")", idx + 1)
        if close == -1:
            return None
        raw_params = rest[idx + 1 : close].strip()
        params = [p.strip() for p in raw_params.split(",") if p.strip()] if raw_params else []
        body = rest[close + 1 :].strip()
        return name, params, body
    body = rest[idx:].strip()
    return name, None, body


def _preprocess_lines_python(
    lines: list[str],
    macros: dict[str, tuple[list[str] | None, str]],
) -> str:
    """Runs pure-Python conditional filtering + icall-relevant macro expansion."""
    # Stack entries: (parent_active, this_branch_active, any_branch_taken)
    stack: list[tuple[bool, bool, bool]] = []
    # Track macros that transitively expand to icall registrations so we skip expanding
    # unrelated C++ code lines (keeps pure-Python mode very fast).
    icall_triggers: set[str] = {"RADICAL_ICALL", "__RADICAL_AUDIT_ICALL__"}

    def refresh_triggers() -> None:
        changed = True
        while changed:
            changed = False
            for mname, (_, mbody) in macros.items():
                if mname in icall_triggers:
                    continue
                if "Registration" in mbody or any(t in mbody for t in icall_triggers):
                    icall_triggers.add(mname)
                    changed = True

    refresh_triggers()

    def active_now() -> bool:
        return all(entry[1] for entry in stack)

    out_lines: list[str] = []
    i = 0
    n = len(lines)
    while i < n:
        raw = lines[i]
        stripped = raw.lstrip()
        if stripped.startswith("#"):
            m = re.match(r"#\s*([a-z]+)\b(.*)$", stripped)
            if m:
                kw, rest = m.group(1), m.group(2)
                if kw == "ifdef":
                    parent = active_now()
                    ident = rest.strip().split()[0] if rest.strip() else ""
                    cond = parent and (ident in macros)
                    stack.append((parent, cond, cond))
                elif kw == "ifndef":
                    parent = active_now()
                    ident = rest.strip().split()[0] if rest.strip() else ""
                    cond = parent and (ident not in macros)
                    stack.append((parent, cond, cond))
                elif kw == "if":
                    parent = active_now()
                    cond = parent and _eval_if_expr(rest, macros)
                    stack.append((parent, cond, cond))
                elif kw == "elif":
                    if stack:
                        parent, _, taken = stack.pop()
                        cond = parent and (not taken) and _eval_if_expr(rest, macros)
                        stack.append((parent, cond, taken or cond))
                elif kw == "else":
                    if stack:
                        parent, _, taken = stack.pop()
                        cond = parent and (not taken)
                        stack.append((parent, cond, True))
                elif kw == "endif":
                    if stack:
                        stack.pop()
                elif active_now():
                    if kw == "define":
                        parsed = _parse_define(rest)
                        if parsed is not None:
                            name, params, body = parsed
                            macros[name] = (params, body)
                            if "Registration" in body or any(t in body for t in icall_triggers):
                                icall_triggers.add(name)
                                refresh_triggers()
                    elif kw == "undef":
                        ident = rest.strip().split()[0] if rest.strip() else ""
                        macros.pop(ident, None)
                        icall_triggers.discard(ident)
            i += 1
            continue

        if not active_now():
            i += 1
            continue

        # Fast skip lines that cannot possibly emit an icall registration.
        if (
            "__RADICAL_AUDIT_FILE__" not in stripped
            and "Registration" not in stripped
            and not any(t in stripped for t in icall_triggers)
        ):
            i += 1
            continue

        # Accumulate multi-line invocations when parentheses aren't balanced yet.
        stmt = raw
        bal = _paren_balance(stmt)
        while bal > 0 and i + 1 < n:
            next_line = lines[i + 1]
            if next_line.lstrip().startswith("#"):
                break
            i += 1
            stmt += " " + next_line
            bal += _paren_balance(next_line)

        expanded = _expand_macros(stmt, macros)
        out_lines.append(expanded)
        i += 1

    return "\n".join(out_lines)


def _extract_with_python(
    files: list[Path],
    radical_root: Path,
    direct_header_text: str,
    defines: list[str],
) -> dict[str, str]:
    base_macros: dict[str, tuple[list[str] | None, str]] = {
        d: (None, "1") for d in defines
    }
    base_macros["RADICAL_ICALL"] = (
        ["icall_name", "ret", "fn", "params"],
        "__RADICAL_AUDIT_ICALL__(icall_name)",
    )
    if direct_header_text:
        _preprocess_lines_python(_strip_comments_and_join_lines(direct_header_text), base_macros)

    chunks: list[str] = []
    for f in files:
        rel = f.relative_to(radical_root).as_posix()
        file_macros = dict(base_macros)
        lines = _strip_comments_and_join_lines(f.read_text(encoding="utf-8"))
        chunks.append(f'__RADICAL_AUDIT_FILE__("{rel}");')
        chunks.append(_preprocess_lines_python(lines, file_macros))
    return _parse_preprocessed_icalls("\n".join(chunks))


# ---------------------------------------------------------------------------
# High-level extraction for both PC and Vita targets
# ---------------------------------------------------------------------------


def extract_registered_icalls(
    radical_root: Path,
    *,
    physics3d: bool = True,
    navmesh: bool = True,
    backend: str = "auto",
) -> tuple[dict[str, str], dict[str, str], str]:
    """Extracts Radical's registered icalls for BOTH PC and Vita (-D__vita__).

    Returns (pc_icalls, vita_icalls, backend_used), where each dict maps
    icall_name -> relative source file path.
    """
    all_files = discover_binding_files(radical_root)
    pc_files = select_target_files(all_files, radical_root, vita=False, physics3d=physics3d, navmesh=navmesh)
    vita_files = select_target_files(all_files, radical_root, vita=True, physics3d=physics3d, navmesh=navmesh)
    direct_header_text = _read_direct_header(radical_root)

    pc_defines: list[str] = []
    vita_defines: list[str] = ["__vita__"]
    if physics3d:
        pc_defines.append("RADICAL_PHYSICS3D")
        vita_defines.append("RADICAL_PHYSICS3D")
    if navmesh:
        pc_defines.append("RADICAL_NAVMESH")
        vita_defines.append("RADICAL_NAVMESH")
    vita_undefs = ["_WIN32", "_WIN64", "__MINGW32__", "__MINGW64__"]

    compiler: str | None = None
    if backend == "auto":
        compiler = find_cpp_preprocessor()
    elif backend == "cpp":
        compiler = find_cpp_preprocessor()
        if not compiler:
            raise RuntimeError("--backend cpp requested, but none of g++, clang++, cpp was found on PATH")
    elif backend != "python":
        raise ValueError(f"unknown backend: {backend!r}")

    if compiler:
        with cf.ThreadPoolExecutor(max_workers=2) as ex:
            f_pc = ex.submit(_extract_with_cpp, compiler, pc_files, radical_root, direct_header_text, pc_defines, [])
            f_vita = ex.submit(
                _extract_with_cpp, compiler, vita_files, radical_root, direct_header_text, vita_defines, vita_undefs
            )
            pc_icalls = f_pc.result()
            vita_icalls = f_vita.result()
        return pc_icalls, vita_icalls, Path(compiler).name

    pc_icalls = _extract_with_python(pc_files, radical_root, direct_header_text, pc_defines)
    vita_icalls = _extract_with_python(vita_files, radical_root, direct_header_text, vita_defines)
    return pc_icalls, vita_icalls, "python"


# ---------------------------------------------------------------------------
# Classification
# ---------------------------------------------------------------------------


def classify_icalls(
    refs: dict[str, dict],
    pc_registered: dict[str, str],
    vita_registered: dict[str, str],
    allowlist: list[str] | None = None,
) -> dict:
    """Classifies every referenced icall into implemented or Classes 1, 2, 3."""
    patterns = allowlist or []

    by_base: dict[tuple[str, str], set[str]] = defaultdict(set)
    for ic in pc_registered:
        by_base[base_key(ic)].add(ic)
    for ic in vita_registered:
        by_base[base_key(ic)].add(ic)

    implemented_both: list[str] = []
    implemented_vita_only: list[str] = []
    class1_vita_parity: list[dict] = []
    class2_signature_mismatch: list[dict] = []
    class3_unimplemented: list[dict] = []

    for ic in sorted(refs):
        meta = refs[ic]
        in_pc = is_implemented(ic, pc_registered)
        in_vita = is_implemented(ic, vita_registered)
        if in_pc and in_vita:
            implemented_both.append(ic)
        elif in_pc and not in_vita:
            class1_vita_parity.append({
                "icall": ic,
                "pc_file": registered_source(ic, pc_registered),
                "occurrences": meta["occurrences"],
                "files": meta["files"],
            })
        elif in_vita and not in_pc:
            implemented_vita_only.append(ic)
        else:
            allowed = matches_allowlist(ic, patterns)
            related = sorted(by_base.get(base_key(ic), set()))
            if related:
                related_entries = [
                    {
                        "icall": r,
                        "pc": is_implemented(r, pc_registered),
                        "vita": is_implemented(r, vita_registered),
                        "file": registered_source(r, vita_registered) or registered_source(r, pc_registered),
                    }
                    for r in related
                ]
                class2_signature_mismatch.append({
                    "icall": ic,
                    "allowlisted": allowed,
                    "related": related_entries,
                    "occurrences": meta["occurrences"],
                    "files": meta["files"],
                })
            else:
                class3_unimplemented.append({
                    "icall": ic,
                    "allowlisted": allowed,
                    "occurrences": meta["occurrences"],
                    "files": meta["files"],
                })

    c2_unallowed = sum(1 for e in class2_signature_mismatch if not e["allowlisted"])
    c2_allowed = len(class2_signature_mismatch) - c2_unallowed
    c3_unallowed = sum(1 for e in class3_unimplemented if not e["allowlisted"])
    c3_allowed = len(class3_unimplemented) - c3_unallowed

    return {
        "summary": {
            "referenced_total": len(refs),
            "implemented_both": len(implemented_both),
            "implemented_vita_only": len(implemented_vita_only),
            "class1_vita_parity": len(class1_vita_parity),
            "class2_signature_mismatch": len(class2_signature_mismatch),
            "class2_unallowlisted": c2_unallowed,
            "class2_allowlisted": c2_allowed,
            "class3_unimplemented": len(class3_unimplemented),
            "class3_unallowlisted": c3_unallowed,
            "class3_allowlisted": c3_allowed,
            "registered_pc": len(pc_registered),
            "registered_vita": len(vita_registered),
        },
        "class1_vita_parity": class1_vita_parity,
        "class2_signature_mismatch": class2_signature_mismatch,
        "class3_unimplemented": class3_unimplemented,
        "implemented_vita_only": implemented_vita_only,
    }


def evaluate_exit_code(
    result: dict,
    *,
    strict: bool = False,
    fail_on_vita_parity: bool = True,
) -> int:
    """Computes CLI exit status (0 = clean, 1 = audit failure)."""
    s = result["summary"]
    if s["class1_vita_parity"] > 0 and (fail_on_vita_parity or strict):
        return 1
    if strict and (s["class2_unallowlisted"] > 0 or s["class3_unallowlisted"] > 0):
        return 1
    return 0


# ---------------------------------------------------------------------------
# Formatting & CLI
# ---------------------------------------------------------------------------


def _format_callers(entry: dict) -> str:
    occ = entry["occurrences"]
    files = entry["files"]
    if not files:
        return ""
    sample = files[0] if len(files) == 1 else f"{files[0]} +{len(files) - 1}"
    return f"[{occ}x in {sample}]"


def format_report(
    report: dict,
    *,
    summary_only: bool = False,
    show_allowlisted: bool = False,
) -> str:
    cfg = report["config"]
    s = report["summary"]
    lines: list[str] = []

    lines.append("Radical Static Icall Audit")
    lines.append(f"  Source:       {cfg['source']} ({cfg['source_files']} file(s))")
    lines.append(f"  Radical root: {cfg['radical_root']}")
    lines.append(
        f"  Config:       physics3d={'ON' if cfg['physics3d'] else 'OFF'}  "
        f"navmesh={'ON' if cfg['navmesh'] else 'OFF'}  "
        f"backend={cfg['backend']}  "
        f"elapsed={s['elapsed_seconds']:.2f}s"
    )
    if cfg.get("allowlist"):
        lines.append(f"  Allowlist:    {cfg['allowlist']}")
    lines.append(
        f"  Registered:   PC={s['registered_pc']}  Vita={s['registered_vita']}"
    )
    lines.append("")
    lines.append("Summary:")
    lines.append(f"  Referenced icalls:                         {s['referenced_total']:>4}")
    lines.append(f"  Implemented (PC & Vita):                   {s['implemented_both']:>4}")
    if s["implemented_vita_only"]:
        lines.append(f"  Implemented (Vita only):                   {s['implemented_vita_only']:>4}")
    lines.append(f"  Class 1 - Vita-only parity regressions:    {s['class1_vita_parity']:>4}")
    lines.append(
        f"  Class 2 - Signature mismatch (HAS_RELATED):{s['class2_signature_mismatch']:>4} "
        f"(unallowlisted={s['class2_unallowlisted']}, allowlisted={s['class2_allowlisted']})"
    )
    lines.append(
        f"  Class 3 - Unimplemented stubs:             {s['class3_unimplemented']:>4} "
        f"(unallowlisted={s['class3_unallowlisted']}, allowlisted={s['class3_allowlisted']})"
    )

    if summary_only:
        return "\n".join(lines)

    c1 = report["class1_vita_parity"]
    if c1:
        lines.append("")
        lines.append(f"=== Class 1: Vita-only parity regressions ({len(c1)}) ===")
        for entry in c1:
            pc_src = f" (PC: {entry['pc_file']})" if entry["pc_file"] else ""
            lines.append(f"  [VITA-GAP] {entry['icall']}{pc_src} {_format_callers(entry)}")

    c2 = report["class2_signature_mismatch"]
    c2_un = [e for e in c2 if not e["allowlisted"]]
    c2_al = [e for e in c2 if e["allowlisted"]]
    if c2_un or (show_allowlisted and c2_al):
        lines.append("")
        lines.append(
            f"=== Class 2: Signature/overload mismatches / HAS_RELATED "
            f"({len(c2_un)} unallowlisted, {len(c2_al)} allowlisted) ==="
        )
        for entry in c2_un:
            rel_desc = ", ".join(
                r["icall"] + (" [PC only]" if r["pc"] and not r["vita"] else "")
                for r in entry["related"][:3]
            )
            extra = f" (+{len(entry['related']) - 3} more)" if len(entry["related"]) > 3 else ""
            lines.append(f"  [HAS_RELATED] {entry['icall']} {_format_callers(entry)}")
            lines.append(f"      related: {rel_desc}{extra}")
        if show_allowlisted:
            for entry in c2_al:
                lines.append(f"  [ALLOWLISTED] {entry['icall']} {_format_callers(entry)}")

    c3 = report["class3_unimplemented"]
    c3_un = [e for e in c3 if not e["allowlisted"]]
    c3_al = [e for e in c3 if e["allowlisted"]]
    if c3_un or (show_allowlisted and c3_al):
        lines.append("")
        lines.append(
            f"=== Class 3: Unimplemented stubs ({len(c3_un)} unallowlisted, {len(c3_al)} allowlisted) ==="
        )
        for entry in c3_un:
            lines.append(f"  [STUB] {entry['icall']} {_format_callers(entry)}")
        if show_allowlisted:
            for entry in c3_al:
                lines.append(f"  [ALLOWLISTED] {entry['icall']} {_format_callers(entry)}")

    return "\n".join(lines)


def build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(
        description="Statically audit referenced Unity icalls against Radical's PC and PS Vita bindings."
    )
    src_group = ap.add_mutually_exclusive_group(required=True)
    src_group.add_argument(
        "--cpp-dir",
        type=Path,
        help="Port's dn2cpp generated cpp/ directory (scans dn2cpp_radical_resolve_icall calls).",
    )
    src_group.add_argument(
        "--icall-list",
        type=Path,
        help="Plain newline-separated file of icall names to audit (supports # comments).",
    )
    ap.add_argument(
        "--radical-root",
        type=Path,
        default=REPO_ROOT,
        help="Path to the Radical repository root (default: auto-detected from script location).",
    )
    ap.add_argument(
        "--physics3d",
        action=argparse.BooleanOptionalAction,
        default=True,
        help="Include RADICAL_PHYSICS3D bindings (default: ON; pass --no-physics3d for 2D ports).",
    )
    ap.add_argument(
        "--navmesh",
        action=argparse.BooleanOptionalAction,
        default=True,
        help="Include RADICAL_NAVMESH bindings (default: ON; pass --no-navmesh for 2D ports).",
    )
    ap.add_argument(
        "--allowlist",
        type=Path,
        default=None,
        help="Optional per-port allowlist file (glob/prefix/exact patterns, # comments).",
    )
    ap.add_argument(
        "--strict",
        action="store_true",
        default=False,
        help="Exit non-zero if any Class 1 Vita-parity gap OR any unallowlisted Class 2/3 stub is found.",
    )
    ap.add_argument(
        "--fail-on-vita-parity",
        action=argparse.BooleanOptionalAction,
        default=True,
        help="Exit non-zero if any Class 1 Vita-only parity gap is found (default: ON).",
    )
    ap.add_argument(
        "--json",
        dest="json_path",
        type=Path,
        default=None,
        help="Write a machine-readable JSON report to this path.",
    )
    ap.add_argument(
        "--backend",
        choices=("auto", "cpp", "python"),
        default="auto",
        help="Preprocessor backend for Radical bindings (default: auto = g++/clang++/cpp with pure-Python fallback).",
    )
    ap.add_argument(
        "--summary-only",
        action="store_true",
        default=False,
        help="Print only the summary counts without listing individual icalls.",
    )
    ap.add_argument(
        "--show-allowlisted",
        action="store_true",
        default=False,
        help="Also list allowlisted Class 2/3 entries in text output.",
    )
    return ap


def run_audit(args: argparse.Namespace) -> tuple[dict, int]:
    t0 = time.perf_counter()
    radical_root = args.radical_root.resolve()

    allowlist_patterns = load_allowlist(args.allowlist.resolve()) if args.allowlist else []

    if args.cpp_dir is not None:
        source_path = args.cpp_dir.resolve()
        # Overlap generated-C++ scanning and Radical binding preprocessing.
        with cf.ThreadPoolExecutor(max_workers=2) as ex:
            f_refs = ex.submit(extract_cpp_icalls, source_path)
            f_reg = ex.submit(
                extract_registered_icalls,
                radical_root,
                physics3d=args.physics3d,
                navmesh=args.navmesh,
                backend=args.backend,
            )
            refs, source_files = f_refs.result()
            pc_reg, vita_reg, backend_used = f_reg.result()
    else:
        source_path = args.icall_list.resolve()
        refs, source_files = extract_list_icalls(source_path)
        pc_reg, vita_reg, backend_used = extract_registered_icalls(
            radical_root,
            physics3d=args.physics3d,
            navmesh=args.navmesh,
            backend=args.backend,
        )

    result = classify_icalls(refs, pc_reg, vita_reg, allowlist=allowlist_patterns)
    elapsed = time.perf_counter() - t0
    result["summary"]["elapsed_seconds"] = round(elapsed, 4)

    report = {
        "schema_version": SCHEMA_VERSION,
        "config": {
            "radical_root": str(radical_root),
            "source": str(source_path),
            "source_kind": "cpp_dir" if args.cpp_dir is not None else "icall_list",
            "source_files": source_files,
            "physics3d": args.physics3d,
            "navmesh": args.navmesh,
            "backend": backend_used,
            "allowlist": str(args.allowlist.resolve()) if args.allowlist else None,
        },
        **result,
    }
    rc = evaluate_exit_code(
        report,
        strict=args.strict,
        fail_on_vita_parity=args.fail_on_vita_parity,
    )
    return report, rc


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        report, rc = run_audit(args)
    except (ValueError, RuntimeError, OSError) as exc:
        print(f"audit_icalls: error: {exc}", file=sys.stderr)
        return 2

    if args.json_path is not None:
        args.json_path.parent.mkdir(parents=True, exist_ok=True)
        args.json_path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    print(
        format_report(
            report,
            summary_only=args.summary_only,
            show_allowlisted=args.show_allowlisted,
        )
    )
    return rc


if __name__ == "__main__":
    sys.exit(main())

"""Maps the C++ compiler's errors in IL2CPP's output back to the IL methods they are in, exactly.

    python -I tools/recovered/cpp_errors.py <il2cpp.log> [--out <file>]

IL2CPP names each method's C++ definition <Type>_<Method>_m<40 hex digits>[_gshared]. For every
`file(line): error Cxxxx` in the build log (and every error inside a libil2cpp template, through its "see
reference to function template instantiation" note), the nearest definition above the line gives the full
generated symbol. `resolve` then turns a symbol into exactly one managed method:

- a non-generic method by its position in <Assembly>_CodeGen.c's s_methodPointers table, which IL2CPP writes
  in metadata order: index i is the method with RID i + 1 of the linked assembly;
- a generic method's code (shared, `_gshared`, or for one value-type instantiation; in Generics*.cpp and not
  in that table) by its type and method names among the generic methods of the game's assemblies, which must
  give exactly one.

Anything else (no definition found, a symbol in no table, several candidates) is an error: the build stops
rather than gate a method that compiled. Prints one line per error site: symbol, error count, first error.
"""

import argparse
import re
import sys
from collections import OrderedDict
from pathlib import Path

ERR = re.compile(r"^(?P<file>[A-Za-z]:\\[^:<>\"|?*]+?\.cpp)\((?P<line>\d+)(?:,\d+)?\): (?:fatal )?error (?P<code>C\d+): (?P<text>.*)$")
HEADER_ERR = re.compile(r"^[A-Za-z]:\\[^:<>\"|?*]+?\.h(?:pp|xx)?\(\d+(?:,\d+)?\): (?:fatal )?error (?P<code>C\d+): (?P<text>.*)$")
NOTE = re.compile(r"^(?P<file>[A-Za-z]:\\[^:<>\"|?*]+?\.cpp)\((?P<line>\d+)(?:,\d+)?\): note: see reference to")
# A C++ method definition: the whole generated symbol.
SIG = re.compile(r"\b(?P<sig>\w+?_m[0-9A-F]{40}(?:_gshared)?)(?:_inline)?\s*\(")
POINTER = re.compile(r"^\s*(?P<sym>\w+_m[0-9A-F]{40}|NULL)\s*,?\s*$")


class ResolveError(Exception):
    pass


def method_at(lines, n):
    for i in range(min(n, len(lines)) - 1, -1, -1):
        line = lines[i]
        if line[:1].isspace() or line.rstrip().endswith(";") or "(" not in line:
            continue
        if not line.startswith(("IL2CPP_EXTERN_C", "IL2CPP_METHOD_ATTR", "inline", "IL2CPP_MANAGED_FORCE_INLINE")):
            continue
        m = SIG.search(line)
        if m:
            return m.group("sig")
    return None


def scan(log_path):
    """{full C++ symbol (None when no definition was found): [error count, first error, file]}, in log order."""
    cache = {}
    found = OrderedDict()
    lines = Path(log_path).read_text(encoding="utf-8", errors="replace").splitlines()
    for at, raw in enumerate(lines):
        m = ERR.match(raw.strip())
        if not m:
            h = HEADER_ERR.match(raw.strip())
            if not h:
                continue
            for note in lines[at + 1:at + 12]:
                n = NOTE.match(note.strip())
                if n:
                    m = ERR.match(f"{n.group('file')}({n.group('line')}): error {h.group('code')}: {h.group('text')}")
                    break
            if not m:
                continue
        path = Path(m.group("file"))
        if path not in cache:
            cache[path] = path.read_text(encoding="utf-8", errors="replace").splitlines() if path.is_file() else []
        sym = method_at(cache[path], int(m.group("line")))
        if sym not in found:
            found[sym] = [0, f"{m.group('code')}: {m.group('text')}", path.name]
        found[sym][0] += 1
    return found


def codegen_table(path):
    """[symbol or None] from <Assembly>_CodeGen.c's s_methodPointers, in order."""
    out, inside = [], False
    for line in Path(path).read_text(encoding="utf-8", errors="replace").splitlines():
        if line.startswith("static Il2CppMethodPointer s_methodPointers["):
            inside = True
            continue
        if inside:
            if line.startswith("};"):
                break
            m = POINTER.match(line)
            if m:
                out.append(None if m.group("sym") == "NULL" else m.group("sym"))
    return out


def resolve(found, tables, methods):
    """Turns scan()'s symbols into {(assembly, managed method): first error}.

    tables:  {assembly: [symbol or None]}      (codegen_table, per game assembly)
    methods: {assembly: [(rid, generic, name, escaped type, escaped method)]}  (ILDump --methods)
    Raises ResolveError naming every symbol that doesn't resolve to exactly one method."""
    by_symbol = {}
    for asm, table in tables.items():
        rows = {r[0]: r for r in methods.get(asm, [])}
        for i, sym in enumerate(table):
            if sym:
                if sym in by_symbol:
                    raise ResolveError(f"{sym} is in two method tables")
                row = rows.get(i + 1)
                if row is None:
                    raise ResolveError(f"{asm}: no method with RID {i + 1} for {sym}")
                by_symbol[sym] = (asm, row[2])
    out, problems = OrderedDict(), []
    for sym, (count, first, file) in found.items():
        if sym is None:
            problems.append(f"an error in {file} outside any method definition: {first}")
            continue
        if sym in by_symbol:
            out.setdefault(by_symbol[sym], first)
            continue
        # Not in a table: a generic method's code, shared (_gshared) or for one value-type instantiation.
        short = re.sub(r"_m[0-9A-F]{40}(_gshared)?$", "", sym)
        cands = [(asm, r[2]) for asm, rows in methods.items() for r in rows
                 if r[1] and f"{r[3]}_{r[4]}" == short]
        if len(cands) != 1:
            problems.append(f"{sym} ({file}) matches {len(cands)} generic methods: " + "; ".join(f"{a} {n}" for a, n in cands))
            continue
        out.setdefault(cands[0], first)
    if problems:
        raise ResolveError("\n".join(problems))
    return out


def read_methods(path):
    rows = []
    for line in Path(path).read_text(encoding="utf-8").splitlines():
        f = line.split("\t")
        if len(f) == 5:
            rows.append((int(f[0]), f[1] == "1", f[2], f[3], f[4]))
    return rows


def read_gate_list(path):
    """The checked-in gate list: {(assembly, managed method)} from `assembly <tab> method` lines."""
    out = set()
    if path.is_file():
        for line in path.read_text(encoding="utf-8").splitlines():
            line = line.split("#", 1)[0].rstrip()
            if line:
                asm, _, name = line.partition("\t")
                out.add((asm.strip(), name.strip()))
    return out


def plan_gates(resolved, allowed):
    """The methods to gate, or ResolveError listing those the checked-in list doesn't allow."""
    missing = [k for k in resolved if k not in allowed]
    if missing:
        raise ResolveError("C++ errors in methods the game pack's gate list doesn't name; add them only "
                           "after reading why they don't compile:\n" +
                           "\n".join(f"{a}\t{n}\t# {resolved[(a, n)]}" for a, n in missing))
    return list(resolved)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("log")
    ap.add_argument("--out")
    a = ap.parse_args()
    found = scan(a.log)
    out = [f"{sym}\t{n}\t{first}" for sym, (n, first, _) in found.items()]
    text = "\n".join(out) + ("\n" if out else "")
    if a.out:
        Path(a.out).write_text(text, encoding="utf-8")
    sys.stdout.write(text)
    print(f"{sum(v[0] for v in found.values())} errors in {len(found)} methods", file=sys.stderr)


if __name__ == "__main__":
    main()

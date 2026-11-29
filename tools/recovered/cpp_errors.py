"""Maps the C++ compiler's errors in IL2CPP's output back to the IL methods they are in.

    python -I tools/recovered/cpp_errors.py <il2cpp.log> [--out <file>]

IL2CPP names each method's C++ definition <Type>_<Method>_m<hash> (InputManager_SetupInternal_m...).
For every `file(line): error Cxxxx` in the build log, the nearest definition above the line names the
method. Prints one line per method:
assembly (the C++ file's stem), method, error count, the first error's text.
"""

import argparse
import re
import sys
from collections import OrderedDict
from pathlib import Path

ERR = re.compile(r"^(?P<file>[A-Za-z]:\\[^(]+\.cpp)\((?P<line>\d+)\): (?:fatal )?error (?P<code>C\d+): (?P<text>.*)$")
HEADER_ERR = re.compile(r"^[A-Za-z]:\\[^(]+\.h\(\d+\): (?:fatal )?error (?P<code>C\d+): (?P<text>.*)$")
NOTE = re.compile(r"^(?P<file>[A-Za-z]:\\[^(]+\.cpp)\((?P<line>\d+)\): note: see reference to")
# A C++ method definition: IL2CPP names it <Type>_<Method>_m<40 hex digits>.
SIG = re.compile(r"\b(?P<sig>\w+?)_m[0-9A-F]{40}(?:_gshared|_inline)?\s*\(")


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
    return "?"


def scan(log_path):
    """{(assembly stem, C++ method name): [error count, first error]}, in the log's order."""
    cache = {}
    found = OrderedDict()
    lines = Path(log_path).read_text(encoding="utf-8", errors="replace").splitlines()
    for at, raw in enumerate(lines):
        m = ERR.match(raw.strip())
        if not m:
            # An error inside a libil2cpp header (a static_assert in a codegen template): the generated
            # file and line are in the "see reference to function template instantiation" note after it.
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
        sig = method_at(cache[path], int(m.group("line")))
        stem = re.sub(r"(__\d+)?$", "", path.stem)
        key = (stem, sig)
        if key not in found:
            found[key] = [0, f"{m.group('code')}: {m.group('text')}"]
        found[key][0] += 1
    return found


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("log")
    ap.add_argument("--out")
    a = ap.parse_args()
    found = scan(a.log)
    out = [f"{stem}\t{sig}\t{n}\t{first}" for (stem, sig), (n, first) in found.items()]
    text = "\n".join(out) + ("\n" if out else "")
    if a.out:
        Path(a.out).write_text(text, encoding="utf-8")
    sys.stdout.write(text)
    print(f"{sum(v[0] for v in found.values())} errors in {len(found)} methods", file=sys.stderr)


if __name__ == "__main__":
    main()

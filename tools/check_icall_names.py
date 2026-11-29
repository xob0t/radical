"""Compares radical's generated icall names with the names GameAssembly.dll asks for.

IL2CPP's generated code resolves each engine icall by a full-name string
("UnityEngine.Screen::get_width()"). radical builds the same names from metadata and
writes them with --dump-icalls. This script pulls the icall strings out of the user's
GameAssembly.dll and reports how many radical reproduces exactly.

    python -I tools/check_icall_names.py <GameAssembly.dll> <dumped names> [--out work/icall-names]

Writes only under --out (default work/icall-names): the DLL's list, the misses both ways.
Nothing from the DLL is printed beyond the counts and up to 20 mismatching names.
"""

import argparse
import os
import re
import sys

# Printable runs that look like a Cecil-style method name with a parameter list.
NAME = re.compile(rb"[A-Za-z_][A-Za-z0-9_.`/<>]*::[A-Za-z0-9_.<>`]+\([A-Za-z0-9_.,`/<>&*\[\]]*\)")


def dll_icall_names(path, prefix):
    data = open(path, "rb").read()
    names = set()
    # Strings in the DLL are NUL-terminated ASCII; take whole runs only.
    for run in re.finditer(rb"[\x20-\x7e]{12,}", data):
        s = run.group(0)
        m = NAME.fullmatch(s)
        if m and s.startswith(prefix):
            names.add(s.decode("ascii"))
    return names


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("dll")
    ap.add_argument("dump")
    ap.add_argument("--out", default=os.path.join("work", "icall-names"))
    ap.add_argument("--prefix", default="UnityEngine.",
                    help="namespace prefix of the DLL strings to compare (default UnityEngine.)")
    args = ap.parse_args()

    dll = dll_icall_names(args.dll, args.prefix.encode())
    ours_all = {l.rstrip("\n") for l in open(args.dump, encoding="utf-8") if l.strip()}
    ours = {n for n in ours_all if n.startswith(args.prefix)}

    matched = dll & ours
    missing = sorted(dll - ours)   # the DLL asks for these and radical does not generate them
    extra = sorted(ours - dll)     # generated from metadata but never asked for by code

    os.makedirs(args.out, exist_ok=True)
    for name, items in (("dll.txt", sorted(dll)), ("missing.txt", missing), ("extra.txt", extra)):
        with open(os.path.join(args.out, name), "w", encoding="utf-8", newline="\n") as f:
            f.writelines(n + "\n" for n in items)

    print(f"GameAssembly icall strings with prefix {args.prefix!r}: {len(dll)}")
    print(f"radical generated names: {len(ours_all)} total, {len(ours)} with that prefix")
    print(f"exact matches: {len(matched)} / {len(dll)}")
    print(f"in the DLL but not generated (would stay unbound): {len(missing)}")
    for n in missing[:20]:
        print("  - " + n)
    print(f"generated but not referenced by the DLL's code: {len(extra)} (see {args.out}/extra.txt)")
    return 0 if not missing else 1


if __name__ == "__main__":
    sys.exit(main())

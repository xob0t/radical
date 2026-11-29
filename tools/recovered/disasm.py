"""Disassembles a range of the user's GameAssembly.dll, for reading a Rewind gap against the native code.

    python -I tools/recovered/disasm.py <GameAssembly.dll> <va> [<count>] [--methods <methods.tsv>]

<va> is a virtual address as Rewind prints it (0x180064C20); <count> instructions (default 60) are printed.
--methods names call targets from a methods table (the T2D port's work/ghidra/tables/methods.tsv: address,
name). Reads only; prints to the console. Needs capstone and pefile.
"""
import argparse
import bisect

import capstone
import pefile


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("dll")
    ap.add_argument("va")
    ap.add_argument("count", nargs="?", type=int, default=60)
    ap.add_argument("--methods")
    a = ap.parse_args()
    names, addrs = {}, []
    if a.methods:
        for line in open(a.methods, encoding="utf-8"):
            f = line.split("\t")
            if f[0].startswith("0x"):
                names[int(f[0], 16)] = f[1]
        addrs = sorted(names)
    pe = pefile.PE(a.dll, fast_load=True)
    base = pe.OPTIONAL_HEADER.ImageBase
    va = int(a.va, 16)
    rva = va - base
    data = pe.get_memory_mapped_image()[rva:rva + a.count * 16]
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    for n, ins in enumerate(md.disasm(data, va)):
        if n >= a.count:
            break
        note = ""
        if ins.mnemonic in ("call", "jmp") and ins.op_str.startswith("0x"):
            t = int(ins.op_str, 16)
            if t in names:
                note = "  ; " + names[t]
            elif addrs:
                i = bisect.bisect_right(addrs, t) - 1
                if i >= 0 and t - addrs[i] < 0x4000:
                    note = f"  ; in {names[addrs[i]]}+0x{t - addrs[i]:x}"
        print(f"{ins.address:x}: {ins.mnemonic} {ins.op_str}{note}")


if __name__ == "__main__":
    main()

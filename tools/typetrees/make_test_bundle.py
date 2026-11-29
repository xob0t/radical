"""Pack serialized files into a small LZ4 UnityFS bundle, to exercise runtime/serialize/bundle.cpp.

    python -I tools/typetrees/make_test_bundle.py <out.bundle> <file> [<file> ...] [--block 4096] [--format 7]

The output is derived from game files, so write it under work/ (gitignored). Blocks are small so
members straddle block boundaries; the blocks info is LZ4HC-compressed like Unity's.
"""

import argparse
import os
import struct
import sys

import lz4.block


def cstr(s):
    return s.encode() + b"\0"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("out")
    ap.add_argument("files", nargs="+")
    ap.add_argument("--block", type=int, default=4096)
    ap.add_argument("--format", type=int, default=7)
    args = ap.parse_args()

    stream = b""
    entries = []
    for path in args.files:
        data = open(path, "rb").read()
        entries.append((len(stream), len(data), 4, os.path.basename(path)))
        stream += data

    blocks, packed = [], b""
    for i in range(0, len(stream), args.block):
        raw = stream[i:i + args.block]
        comp = lz4.block.compress(raw, mode="high_compression", store_size=False)
        blocks.append((len(raw), len(comp), 3))  # 3 = LZ4HC
        packed += comp

    info = b"\0" * 16 + struct.pack(">i", len(blocks))
    info += b"".join(struct.pack(">IIH", u, c, f) for u, c, f in blocks)
    info += struct.pack(">i", len(entries))
    info += b"".join(struct.pack(">qqI", o, s, fl) + cstr(n) for o, s, fl, n in entries)
    info_packed = lz4.block.compress(info, mode="high_compression", store_size=False)

    flags = 0x40 | 3  # combined directory + blocks, LZ4HC blocks info
    head = cstr("UnityFS") + struct.pack(">I", args.format) + cstr("5.x.x") + cstr("6000.0.60f1")
    fixed_len = len(head) + 8 + 12
    pad = (-fixed_len) % 16 if args.format >= 7 else 0
    total = fixed_len + pad + len(info_packed) + len(packed)
    head += struct.pack(">qIII", total, len(info_packed), len(info), flags)
    out = head + b"\0" * pad + info_packed + packed
    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    with open(args.out, "wb") as f:
        f.write(out)
    print(f"{args.out}: {len(entries)} members, {len(blocks)} blocks, {len(out)} bytes")
    return 0


if __name__ == "__main__":
    sys.exit(main())

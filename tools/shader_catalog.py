"""Build radical-shaders.bin from a final, stationary Unity data directory. See docs/shader-catalog.md."""
import argparse
import datetime
import os
from pathlib import Path
import re
import struct
import subprocess
import zlib

BUILTINS = ("Resources/unity default resources", "Resources/unity_builtin_extra")


def roots(data):
    files = {"globalgamemanagers"}
    for path in data.iterdir():
        if re.fullmatch(r"level[0-9]+|.*\.assets", path.name, re.I):
            files.add(path.name)
    files.update(name for name in BUILTINS if (data / name).exists())
    return files


def scan(dump, data, schemas, name):
    """Use the player's typed reader and external path rules. Never publish partial subprocess output."""
    result = subprocess.run([dump, data, "--schemas", schemas, "--file", name, "--shader-names"],
                            stdout=subprocess.PIPE, check=True)
    lines = result.stdout.decode("ascii").splitlines()
    shaders, externals = [], []
    for line in lines[:-1]:
        kind, encoded = line.split(" ")
        value = bytes.fromhex(encoded).decode("utf-8")
        if not value or "\0" in value or kind not in ("E", "S"):
            raise ValueError(f"{name}: invalid scan record")
        (externals if kind == "E" else shaders).append(value)
    if not lines or lines[-1] != f"end {len(externals)} {len(shaders)}":
        raise ValueError(f"{name}: incomplete scan")
    return shaders, externals


def identity(path, vita):
    st = path.stat()
    if vita:
        # sceIoGetstat exposes a broken-down timestamp, to microseconds.
        sec, ns = divmod(st.st_mtime_ns, 10**9)
        dt = datetime.datetime.fromtimestamp(sec, datetime.timezone.utc)
        return st.st_size, int(dt.strftime("%Y%m%d%H%M%S")), ns // 1000
    if os.name == "nt":
        return st.st_size, st.st_mtime_ns, st.st_birthtime_ns if hasattr(st, "st_birthtime_ns") else st.st_ctime_ns
    return st.st_size, st.st_mtime_ns, st.st_ctime_ns


def generate(data, schemas, dump, vita=False):
    initial = roots(data)
    pending = set(initial)
    files, names = {}, set()
    while pending:
        name = pending.pop()
        if name in files:
            continue
        if "\\" in name or ":" in name or ".." in name or any(part in ("", ".") for part in name.split("/")):
            raise ValueError(f"unsupported external path: {name!r}")
        files[name] = identity(data / name, vita)
        shaders, externals = scan(dump, data, schemas, name)
        names.update(shaders)
        pending.update(n for n in externals if n not in files)
    if len({s.lower() for s in files}) != len(files):
        raise ValueError("ambiguous serialized file casing")
    if initial != roots(data) or any(identity(data / n, vita) != stamp for n, stamp in files.items()):
        raise ValueError("data changed during scan")

    payload = bytearray(struct.pack("<4sII", b"RSC1", len(files), len(names)))
    for name, stamp in sorted(files.items()):
        payload += name.encode() + b"\0" + struct.pack("<QQQ", *stamp)
    for name in sorted(names):
        payload += name.encode() + b"\0"
    payload += struct.pack("<I", zlib.crc32(payload))
    if len(payload) > 1024 * 1024:
        raise ValueError("catalog exceeds runtime limit")
    return payload


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("data", type=Path)
    parser.add_argument("--schemas", type=Path, default=Path("work/typetrees"))
    parser.add_argument("--dump", type=Path, default=Path("build/radical-dump"))
    parser.add_argument("--vita", action="store_true", help="use UTC Vita timestamps (requires preserved mtimes)")
    parser.add_argument("-o", type=Path, required=True)
    args = parser.parse_args()
    catalog = generate(args.data, args.schemas, args.dump, args.vita)
    args.o.write_bytes(catalog)
    files, names = struct.unpack_from("<II", catalog, 4)
    print(f"{args.o}: {files} files, {names} unique shader names, {len(catalog)} bytes")


if __name__ == "__main__":
    main()

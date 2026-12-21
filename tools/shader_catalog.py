"""Build radical-shaders.bin from a final, stationary Unity data directory. See docs/shader-catalog.md."""
import argparse
from pathlib import Path
import re
import struct
import subprocess
import zlib

BUILTINS = ("Resources/unity default resources", "Resources/unity_builtin_extra")
ASCII_LOWER = str.maketrans("ABCDEFGHIJKLMNOPQRSTUVWXYZ", "abcdefghijklmnopqrstuvwxyz")


def actual_name(data, name):
    """Fold ASCII as AssetDatabase::file does and keep the on-disk spelling for case-sensitive hosts."""
    if "\\" in name or ":" in name or ".." in name or any(part in ("", ".") for part in name.split("/")):
        raise ValueError(f"unsupported external path: {name!r}")
    path = data
    for part in name.split("/"):
        key = part.translate(ASCII_LOWER)
        matches = [p for p in path.iterdir() if p.name.translate(ASCII_LOWER) == key]
        if not matches:
            raise FileNotFoundError(data / name)
        if len(matches) != 1:
            raise ValueError(f"ambiguous serialized file casing: {name}")
        path = matches[0]
    return path.relative_to(data).as_posix()


def roots(data):
    files = {actual_name(data, "globalgamemanagers")}
    for path in data.iterdir():
        if re.fullmatch(r"level[0-9]+|.*\.assets", path.name, re.I) and path.is_file():
            files.add(path.name)
    for name in BUILTINS:
        try:
            actual = actual_name(data, name)
        except FileNotFoundError:
            continue
        if (data / actual).is_file():
            files.add(actual)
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


def checksum(path):
    crc = 0
    with path.open("rb") as f:
        while chunk := f.read(65536):
            crc = zlib.crc32(chunk, crc)
    return crc


def generate(data, schemas, dump):
    initial = roots(data)
    ggm = data / actual_name(data, "globalgamemanagers")
    build_crc = checksum(ggm)
    pending = set(initial)
    files, names = {}, set()
    while pending:
        name = actual_name(data, pending.pop())
        if name in files:
            continue
        files[name] = (data / name).stat()
        shaders, externals = scan(dump, data, schemas, name)
        names.update(shaders)
        pending.update(n for n in externals if n not in files)
    # Only check for concurrent writes during generation. No timestamps travel with the pack.
    if initial != roots(data) or checksum(ggm) != build_crc:
        raise ValueError("data changed during scan")
    for name, before in files.items():
        after = (data / name).stat()
        if before.st_size != after.st_size or before.st_mtime_ns != after.st_mtime_ns:
            raise ValueError(f"{name} changed during scan")

    payload = bytearray(struct.pack("<4sIII", b"RSC2", len(files), len(names), build_crc))
    for name, stamp in sorted(files.items()):
        payload += name.encode() + b"\0" + struct.pack("<Q", stamp.st_size)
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
    parser.add_argument("-o", type=Path, required=True)
    args = parser.parse_args()
    catalog = generate(args.data, args.schemas, args.dump)
    args.o.write_bytes(catalog)
    files, names = struct.unpack_from("<II", catalog, 4)
    print(f"{args.o}: {files} files, {names} unique shader names, {len(catalog)} bytes")


if __name__ == "__main__":
    main()

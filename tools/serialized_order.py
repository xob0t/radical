"""Build a port's startup order and pack a staged format-22 serialized file. See docs/serialized-order.md."""
import argparse
from bisect import bisect_right
from dataclasses import dataclass
import hashlib
from pathlib import Path
import struct
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
from recovered import engine_classes  # noqa: E402

MAX_SIZE = 32 * 1024
RECORD = struct.Struct("<qQIi")


@dataclass(frozen=True)
class Object:
    path_id: int
    start: int  # absolute
    size: int
    type_index: int
    cls: int
    record: int


class Layout:
    """Parse only through the object table. Keep the rest of the metadata and the gap before data intact."""

    def __init__(self, data):
        self.data = data
        if len(data) < 12 or struct.unpack_from(">I", data, 8)[0] != 22:
            raise ValueError("expected serialized file format 22")
        if len(data) < 48 or data[16]:
            raise ValueError("expected a full header and little-endian metadata")
        size, length, self.base = struct.unpack_from(">IQQ", data, 20)
        if length != len(data) or not 48 + size <= self.base <= length or self.base % 8:
            raise ValueError("invalid file length or data offset")
        meta = data[:48 + size]
        try:
            p = meta.index(b"\0", 48) + 5  # Unity version, platform
            trees = bool(meta[p])
            count, = struct.unpack_from("<i", meta, p + 1)
            p += 5
            classes = []
            if count < 0:
                raise ValueError("invalid type count")
            for _ in range(count):
                cls, end = engine_classes.type_entry(meta, p, 22, trees)
                if not p < end <= len(meta):
                    raise ValueError("invalid type table")
                classes.append(cls)
                p = end
            count, = struct.unpack_from("<i", meta, p)
        except (IndexError, struct.error, ValueError) as e:
            raise ValueError("invalid serialized metadata") from e
        p = (p + 4 + 3) & ~3  # absolute 4-byte alignment before each 24-byte record
        if count < 0 or (count and p + count * RECORD.size > len(meta)):
            raise ValueError("invalid object count")
        self.objects = {}
        for _ in range(count):
            pid, offset, n, typ = RECORD.unpack_from(meta, p)
            start = self.base + offset
            if pid in self.objects or not 0 <= typ < len(classes) or start + n > length:
                raise ValueError(f"invalid or duplicate object {pid}")
            self.objects[pid] = Object(pid, start, n, typ, classes[typ], p)
            p += RECORD.size
        self.physical = sorted(self.objects.values(), key=lambda o: o.start)
        # Infer alignment as in scene cuts. Empty records have no payload to align.
        self.alignment = 16
        end = self.base
        for o in self.physical:
            if o.size:
                while (o.start - self.base) % self.alignment:
                    self.alignment //= 2
                if o.start < end:
                    raise ValueError(f"overlapping object {o.path_id}")
                end = o.start + o.size

    def trace_ids(self, name, lines):
        bodies = [o for o in self.physical if o.size]
        starts = [o.start for o in bodies]
        for kind, frame, file, offset, length in rows(lines):
            if kind != "range" or file != name:
                continue
            start, n = int(offset), int(length)
            i = bisect_right(starts, start) - 1
            if i >= 0 and n > 0 and start + n <= bodies[i].start + bodies[i].size:
                yield bodies[i].path_id

    def select(self, name, lines, max_size):
        """Order rows: file, path ID, optionally class and size. Check before deduplicating."""
        for fields in rows(lines):
            if not 2 <= len(fields) <= 4:
                raise ValueError(f"bad order row: {fields}")
            if fields[0] != name:
                continue
            o = self.objects.get(int(fields[1]))
            if o and 0 < o.size <= max_size and all(
                    not field or int(field) == value for field, value in zip(fields[2:], (o.cls, o.size))):
                yield o.path_id

    def pack(self, ids):
        if not ids:
            return self.data
        out = bytearray(self.data[:self.base])
        # dict preserves first occurrence. Unlisted objects stay in physical order, even after an earlier cut.
        order = dict.fromkeys(ids)
        order.update((o.path_id, None) for o in self.physical)
        src = memoryview(self.data)
        for pid in order:
            o = self.objects[pid]
            out.extend(b"\0" * (-(len(out) - self.base) % self.alignment))
            struct.pack_into("<Q", out, o.record + 8, len(out) - self.base)
            out.extend(src[o.start:o.start + o.size])
        struct.pack_into(">Q", out, 24, len(out))
        return bytes(out)

    def verify(self, data):
        other = Layout(data)
        if self.base != other.base or len(self.objects) != len(other.objects):
            raise ValueError("data offset or object count changed")
        header = bytearray(self.data[:self.base])
        struct.pack_into(">Q", header, 24, len(data))
        a, b = memoryview(self.data), memoryview(data)
        for old, new in zip(self.objects.values(), other.objects.values()):
            if (old.path_id, old.type_index, old.size, old.record) != (
                    new.path_id, new.type_index, new.size, new.record):
                raise ValueError(f"object table changed at {old.path_id}")
            if ((new.size and (new.start - self.base) % self.alignment) or
                    a[old.start:old.start + old.size] != b[new.start:new.start + new.size]):
                raise ValueError(f"alignment or payload changed at {old.path_id}")
            struct.pack_into("<Q", header, old.record + 8, new.start - self.base)
        if header != b[:self.base]:
            raise ValueError("serialized metadata changed")


def rows(lines):
    for line in lines:
        if line.strip() and not line.startswith("#"):
            yield line.rstrip("\r\n").split("\t")


def first_use(lines, scenes):
    for scene, kind, file, pid, flags, cls, size, *_ in rows(lines):
        # Only obj rows feed the worker's serialized ranges. tex rows name texel reads.
        if kind == "obj" and (not scenes or scene in scenes):
            yield f"{file}\t{pid}\t{cls}\t{size}"


def make_order(layout, name, trace=(), first=(), scenes=(), max_size=MAX_SIZE):
    ids = dict.fromkeys(pid for pid in layout.trace_ids(name, trace) if layout.objects[pid].size <= max_size)
    ids.update(dict.fromkeys(layout.select(name, first_use(first, scenes), max_size)))
    yield "# file\tpath_id\tclass\tsize\n"
    for pid in ids:
        o = layout.objects[pid]
        yield f"{name}\t{pid}\t{o.cls}\t{o.size}\n"


def repack(name, data, order, max_size=MAX_SIZE):
    """For port stagers (including Python in the browser). order is an iterable of TSV lines."""
    layout = Layout(data)
    packed = layout.pack(list(layout.select(name, order, max_size)))
    layout.verify(packed)
    return packed


def lines(paths):
    for path in paths:
        with path.open(encoding="utf-8", errors="replace") as f:
            yield from f


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    make = commands.add_parser("make", help="map startup reads, then append first-use entries")
    pack = commands.add_parser("pack", help="pack and verify a separate overlay or staged file")
    for cmd in (make, pack):
        cmd.add_argument("source", type=Path)
        cmd.add_argument("-o", "--output", required=True, type=Path)
        cmd.add_argument("--max-size", type=int, default=MAX_SIZE, help="inclusive byte limit (default 32768)")
        cmd.add_argument("--expect-sha256", help="require this exact input")
    make.add_argument("--trace", action="append", type=Path, default=[])
    make.add_argument("--first-use", action="append", type=Path, default=[])
    make.add_argument("--scene", action="append", default=[], help="include these first-use scenes (default all)")
    pack.add_argument("--order", type=Path, required=True)
    args = parser.parse_args()
    if args.max_size < 0:
        parser.error("--max-size must be nonnegative")
    try:
        inputs = [args.source, *(args.trace + args.first_use if args.command == "make" else [args.order])]
        if args.output.exists() and any(args.output.samefile(path) for path in inputs):
            parser.error("output must be separate from all inputs")
        data = args.source.read_bytes()
        if args.expect_sha256 is not None and hashlib.sha256(data).hexdigest() != args.expect_sha256.lower():
            raise ValueError("input SHA-256 mismatch")
        name = args.source.name
        layout = Layout(data)
        if args.command == "make":
            if not (args.trace or args.first_use):
                parser.error("provide --trace and/or --first-use")
            order = make_order(layout, name, lines(args.trace), lines(args.first_use), args.scene, args.max_size)
            args.output.write_text("".join(order), encoding="utf-8", newline="\n")
            return
        ids = list(dict.fromkeys(layout.select(name, lines([args.order]), args.max_size)))
        packed = layout.pack(ids)
        with tempfile.TemporaryDirectory(dir=args.output.parent) as tmp:
            candidate = Path(tmp) / name
            candidate.write_bytes(packed)
            layout.verify(candidate.read_bytes())
            candidate.replace(args.output)
        print(f"{name}: packed {len(ids)}, verified {len(layout.objects)} objects, "
              f"{len(packed)} bytes, SHA-256 {hashlib.sha256(packed).hexdigest()}")
    except (OSError, ValueError) as e:
        parser.error(str(e))


if __name__ == "__main__":
    main()

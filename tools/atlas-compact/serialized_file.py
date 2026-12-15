"""Lightweight Unity SerializedFile reader, surgical format-22 rewriter, and synthetic builder.

Matches runtime/serialize/serialized_file.cpp byte for byte. Reads only the file header and metadata table on open
so large multi-hundred-MB asset files can be audited without loading untouched Texture2D blobs into memory.
"""

from __future__ import annotations

import struct
import sys
from dataclasses import dataclass
from pathlib import Path

_HERE = str(Path(__file__).resolve().parent)
if _HERE not in sys.path:
    sys.path.insert(0, _HERE)

from rtts import Schema, SchemaLoader, TypeNode, build_tree

HEADER_22 = 48
MONO_BEHAVIOUR_CID = 114


def looks_like_serialized_file(path: Path) -> bool:
    """Quick header check matching runtime/serialize/serialized_file.cpp looks_serialized()."""
    try:
        file_len = path.stat().st_size
        if file_len < 20:
            return False
        with open(path, "rb") as f:
            head = f.read(48)
    except OSError:
        return False
    if len(head) < 20:
        return False
    _meta, fsz, fmt, _off = struct.unpack_from(">IIII", head, 0)
    if fmt < 9 or fmt > 50:
        return False
    if fmt >= 22:
        if len(head) < HEADER_22:
            return False
        _m2, fsz64, _o2 = struct.unpack_from(">IQQ", head, 20)
        return fsz64 == file_len
    return fsz == file_len


class SerializedFileError(Exception):
    pass


@dataclass
class SerializedType:
    class_id: int
    stripped: bool
    script_type_index: int
    tree: TypeNode | None = None


@dataclass
class ObjectRecord:
    path_id: int
    byte_start: int  # absolute file offset
    byte_size: int
    type_index: int
    class_id: int
    record_offset: int  # absolute file offset of this object's table entry


class _Reader:
    def __init__(self, buf: bytes | memoryview, big_endian: bool = False, pos: int = 0):
        self.buf = memoryview(buf)
        self.end = len(self.buf)
        self.pos = pos
        self.e = ">" if big_endian else "<"

    def align4(self) -> None:
        self.pos = (self.pos + 3) & ~3

    def take(self, n: int) -> bytes:
        if n < 0 or self.pos + n > self.end:
            raise SerializedFileError(f"truncated metadata at {self.pos}+{n}/{self.end}")
        v = bytes(self.buf[self.pos:self.pos + n])
        self.pos += n
        return v

    def unpack(self, fmt: str):
        sz = struct.calcsize(self.e + fmt)
        if self.pos + sz > self.end:
            raise SerializedFileError(f"truncated metadata reading {fmt} at {self.pos}/{self.end}")
        vals = struct.unpack_from(self.e + fmt, self.buf, self.pos)
        self.pos += sz
        return vals[0] if len(vals) == 1 else vals

    def cstr(self) -> str:
        start = self.pos
        while self.pos < self.end and self.buf[self.pos] != 0:
            self.pos += 1
        if self.pos >= self.end:
            raise SerializedFileError(f"unterminated cstr at {start}")
        s = bytes(self.buf[start:self.pos]).decode("utf-8", "surrogateescape")
        self.pos += 1
        return s


def _parse_embedded_tree(r: _Reader, fmt: int, common: dict[int, str] | None) -> TypeNode | None:
    node_count, str_size = r.unpack("ii")
    node_size = 32 if fmt >= 19 else 24
    if node_count <= 0 or str_size < 0:
        raise SerializedFileError(f"bad embedded type tree: nodes={node_count}, str={str_size}")
    nodes_at = r.pos
    strbuf_at = nodes_at + node_count * node_size
    if strbuf_at + str_size > r.end:
        raise SerializedFileError("embedded type tree out of range")
    strbuf = r.buf[strbuf_at:strbuf_at + str_size]

    def resolve_str(v: int) -> str:
        if v & 0x80000000:
            off = v & 0x7FFFFFFF
            return common.get(off, f"?{off}") if common else f"?{off}"
        if v >= str_size:
            return "?"
        end = v
        while end < str_size and strbuf[end] != 0:
            end += 1
        return bytes(strbuf[v:end]).decode("utf-8", "surrogateescape")

    raw_nodes = []
    for _ in range(node_count):
        ver, lvl, tfl, toff, noff, bsz, _idx, mfl = r.unpack("hBBIIiiI")
        if fmt >= 19:
            r.unpack("Q")  # ref type hash
        raw_nodes.append((lvl, tfl, ver, resolve_str(toff), resolve_str(noff), bsz, mfl))
    r.pos = strbuf_at + str_size
    return build_tree(raw_nodes)


class SerializedFile:
    """Parsed Unity SerializedFile header, metadata, externals, and object index."""

    def __init__(
        self,
        path: Path | None,
        data: bytes | None,
        schema_common: dict[int, str] | None = None,
        schema_loader: SchemaLoader | None = None,
    ):
        self.path = path
        self._mem: bytes | None = data
        self._fh = None
        if data is not None:
            file_len = len(data)
            head = data[:48]
        else:
            assert path is not None
            file_len = path.stat().st_size
            with open(path, "rb") as f:
                head = f.read(48)

        if len(head) < 20:
            raise SerializedFileError(f"{path or '<bytes>'}: too small for SerializedFile header")
        meta_size, file_size, fmt, data_offset = struct.unpack_from(">IIII", head, 0)
        if fmt < 9 or fmt > 50:
            raise SerializedFileError(f"{path or '<bytes>'}: unsupported format {fmt}")
        big_endian = head[16] != 0
        header_size = 20
        if fmt >= 22:
            if len(head) < HEADER_22:
                raise SerializedFileError(f"{path or '<bytes>'}: truncated format 22 header")
            meta_size, file_size, data_offset = struct.unpack_from(">IQQ", head, 20)
            header_size = HEADER_22

        if file_size != file_len:
            raise SerializedFileError(f"{path or '<bytes>'}: header file_size={file_size} != actual {file_len}")
        meta_end = header_size + meta_size
        if meta_end > file_len:
            raise SerializedFileError(f"{path or '<bytes>'}: metadata past EOF ({meta_end} > {file_len})")

        if data is not None:
            meta_buf = data[:meta_end]
        else:
            with open(path, "rb") as f:
                meta_buf = f.read(meta_end)

        self.format = fmt
        self.big_endian = big_endian
        self.header_size = header_size
        self.metadata_size = meta_size
        self.file_size = file_size
        self.data_offset = data_offset

        r = _Reader(meta_buf, big_endian=big_endian, pos=header_size)
        self.unity_version = r.cstr() if fmt >= 7 else ""
        self.platform = r.unpack("i") if fmt >= 8 else 0
        self.enable_type_tree = bool(r.unpack("B")) if fmt >= 13 else False

        # Load Unity's common string table BEFORE parsing embedded type trees so 0x80000000|offset names resolve.
        if self.enable_type_tree and schema_common is None and self.unity_version:
            loader = schema_loader if schema_loader is not None else SchemaLoader(None)
            try:
                schema_common = loader.get(self.unity_version).common_strings
            except Exception:  # noqa: BLE001
                schema_common = None

        type_count = r.unpack("i")
        if type_count < 0:
            raise SerializedFileError(f"{path or '<bytes>'}: bad type count {type_count}")
        self.types: list[SerializedType] = []
        for _ in range(type_count):
            self.types.append(self._parse_type(r, False, schema_common))

        big_id = r.unpack("i") if (7 <= fmt < 14) else 0

        obj_count = r.unpack("i")
        if obj_count < 0:
            raise SerializedFileError(f"{path or '<bytes>'}: bad object count {obj_count}")
        self.objects: list[ObjectRecord] = []
        self.objects_by_pid: dict[int, ObjectRecord] = {}
        for _ in range(obj_count):
            if big_id:
                rec_off = r.pos
                pid = r.unpack("q")
            elif fmt < 14:
                rec_off = r.pos
                pid = r.unpack("i")
            else:
                r.align4()
                rec_off = r.pos
                pid = r.unpack("q")
            rel_start = r.unpack("Q") if fmt >= 22 else r.unpack("I")
            abs_start = data_offset + rel_start
            size = r.unpack("I")
            type_id = r.unpack("i")
            if fmt < 16:
                cid = r.unpack("H")
                t_idx = next((i for i, t in enumerate(self.types) if t.class_id == type_id), -1)
            else:
                if type_id < 0 or type_id >= len(self.types):
                    raise SerializedFileError(f"{path or '<bytes>'}: object type_index {type_id} out of range")
                t_idx = type_id
                cid = self.types[t_idx].class_id
            if fmt < 11:
                r.unpack("H")
            if 11 <= fmt < 17:
                r.unpack("h")
            if fmt in (15, 16):
                r.unpack("B")
            if abs_start > file_len or size > file_len - abs_start:
                raise SerializedFileError(f"{path or '<bytes>'}: object {pid} out of range")
            rec = ObjectRecord(pid, abs_start, size, t_idx, cid, rec_off)
            self.objects.append(rec)
            self.objects_by_pid[pid] = rec

        if fmt >= 11:
            scount = r.unpack("i")
            for _ in range(scount):
                r.unpack("i")
                if fmt < 14:
                    r.unpack("i")
                else:
                    r.align4()
                    r.unpack("q")

        ext_count = r.unpack("i")
        self.externals: list[str] = []
        for _ in range(ext_count):
            if fmt >= 6:
                r.cstr()
            if fmt >= 5:
                r.take(16)
                r.unpack("i")
            self.externals.append(r.cstr())

    def _parse_type(self, r: _Reader, is_ref: bool, common: dict[int, str] | None) -> SerializedType:
        fmt = self.format
        cid = r.unpack("i")
        stripped = bool(r.unpack("B")) if fmt >= 16 else False
        script_idx = r.unpack("h") if fmt >= 17 else -1
        if fmt >= 13:
            if (is_ref and script_idx >= 0) or (fmt < 16 and cid < 0) or (fmt >= 16 and cid == MONO_BEHAVIOUR_CID):
                r.take(16)
            r.take(16)
        tree = None
        if self.enable_type_tree:
            tree = _parse_embedded_tree(r, fmt, common)
            if fmt >= 21:
                if is_ref:
                    r.cstr()
                    r.cstr()
                    r.cstr()
                else:
                    dep_n = r.unpack("i")
                    if dep_n < 0:
                        raise SerializedFileError("negative type dependency count")
                    r.take(dep_n * 4)
        return SerializedType(cid, stripped, script_idx, tree)

    @classmethod
    def open(
        cls,
        path: str | Path,
        schema_common: dict[int, str] | None = None,
        schema_loader: SchemaLoader | None = None,
    ) -> SerializedFile:
        return cls(Path(path), None, schema_common=schema_common, schema_loader=schema_loader)

    @classmethod
    def from_bytes(
        cls,
        data: bytes,
        name: str = "<bytes>",
        schema_common: dict[int, str] | None = None,
        schema_loader: SchemaLoader | None = None,
    ) -> SerializedFile:
        return cls(Path(name), data, schema_common=schema_common, schema_loader=schema_loader)

    def read_object_bytes(self, rec: ObjectRecord) -> bytes:
        if self._mem is not None:
            return self._mem[rec.byte_start:rec.byte_start + rec.byte_size]
        if self._fh is None:
            assert self.path is not None
            self._fh = open(self.path, "rb")
        self._fh.seek(rec.byte_start)
        b = self._fh.read(rec.byte_size)
        if len(b) != rec.byte_size:
            raise SerializedFileError(f"{self.path}: short read on object {rec.path_id}")
        return b

    def close(self) -> None:
        if self._fh is not None:
            self._fh.close()
            self._fh = None

    def __enter__(self) -> SerializedFile:
        return self

    def __exit__(self, *exc) -> None:
        self.close()

    def type_tree_for(self, rec: ObjectRecord, schema: Schema | None) -> TypeNode | None:
        if 0 <= rec.type_index < len(self.types) and self.types[rec.type_index].tree is not None:
            return self.types[rec.type_index].tree
        if schema is not None:
            cs = schema.classes.get(rec.class_id)
            if cs is not None:
                return cs.root
        return None

    def rewrite(self, modifications: dict[int, bytes]) -> bytes:
        """Rewrites a format-22 little-endian SerializedFile replacing only the listed path_ids' raw payloads.

        Every untouched object's bytes, the object table order, all path_ids, and the data alignment are preserved.
        """
        if self.format != 22:
            raise SerializedFileError(f"{self.path}: rewrite supports format 22 only (got {self.format})")
        if self.big_endian:
            raise SerializedFileError(f"{self.path}: big-endian rewrite not supported")
        unknown = set(modifications) - set(self.objects_by_pid)
        if unknown:
            raise SerializedFileError(f"{self.path}: unknown path_ids {sorted(unknown)[:5]}")

        if self._mem is not None:
            orig = self._mem
        else:
            assert self.path is not None
            orig = self.path.read_bytes()

        if not self.objects:
            return orig

        order = sorted(self.objects, key=lambda o: o.byte_start)
        starts = [o.byte_start - self.data_offset for o in order]
        align = 16
        while align > 1 and any(s % align for s in starts):
            align //= 2

        out = bytearray(orig[:self.data_offset])
        for o in order:
            rem = (len(out) - self.data_offset) % align
            if rem:
                out.extend(b"\0" * (align - rem))
            rel = len(out) - self.data_offset
            body = modifications[o.path_id] if o.path_id in modifications else orig[o.byte_start:o.byte_start + o.byte_size]
            # Verify the original record at o.record_offset before patching in place.
            exp_pid, exp_rel, exp_sz, exp_ti = struct.unpack_from("<qQIi", orig, o.record_offset)
            if (exp_pid, exp_rel, exp_sz, exp_ti) != (o.path_id, o.byte_start - self.data_offset, o.byte_size, o.type_index):
                raise SerializedFileError(f"{self.path}: object table mismatch at {o.path_id}")
            struct.pack_into("<QI", out, o.record_offset + 8, rel, len(body))
            out.extend(body)

        last = order[-1]
        out.extend(orig[last.byte_start + last.byte_size:])
        struct.pack_into(">Q", out, 24, len(out))
        return bytes(out)


def build_synthetic_format22(
    unity_version: str,
    objects: list[tuple[int, int, bytes]],
    externals: list[str] = (),
    platform: int = 19,
    align: int = 8,
    big_endian: bool = False,
    embedded_trees: dict[int, tuple[list[tuple[int, int, int, int, int, int, int]], bytes]] | None = None,
) -> bytes:
    """Builds a valid Unity Format-22 SerializedFile for testing.

    `objects` is a list of (path_id, class_id, raw_bytes).
    If `embedded_trees` is provided ({class_id: (nodes, strbuf)}), sets enable_type_tree=True and embeds those
    blobs (each node tuple: (version, level, type_flags, type_off, name_off, byte_size, meta_flag)).
    """
    e = ">" if big_endian else "<"
    class_ids = sorted({cid for _, cid, _ in objects})
    type_index_of = {cid: i for i, cid in enumerate(class_ids)}
    has_tt = bool(embedded_trees)

    meta = bytearray()
    meta.extend(unity_version.encode("utf-8") + b"\0")
    meta.extend(struct.pack(e + "i", platform))
    meta.extend(struct.pack(e + "B", 1 if has_tt else 0))

    # Types table
    meta.extend(struct.pack(e + "i", len(class_ids)))
    for cid in class_ids:
        meta.extend(struct.pack(e + "iBh", cid, 0, -1))
        if cid == MONO_BEHAVIOUR_CID:
            meta.extend(b"\0" * 16)
        meta.extend(b"\0" * 16)  # old_type_hash
        if has_tt:
            assert embedded_trees is not None
            nodes, strbuf = embedded_trees[cid]
            meta.extend(struct.pack(e + "ii", len(nodes), len(strbuf)))
            for idx, (ver, lvl, tfl, toff, noff, bsz, mfl) in enumerate(nodes):
                meta.extend(struct.pack(e + "hBBIIiiIQ", ver, lvl, tfl, toff, noff, bsz, idx, mfl, 0))
            meta.extend(strbuf)
            meta.extend(struct.pack(e + "i", 0))  # dependencies (format >= 21)

    # Object table (align to 4 relative to file start = HEADER_22 + len(meta))
    meta.extend(struct.pack(e + "i", len(objects)))
    body = bytearray()
    for pid, cid, raw in objects:
        while (HEADER_22 + len(meta)) & 3:
            meta.append(0)
        rem = len(body) % align
        if rem:
            body.extend(b"\0" * (align - rem))
        rel = len(body)
        body.extend(raw)
        meta.extend(struct.pack(e + "qQIi", pid, rel, len(raw), type_index_of[cid]))

    # Script types (empty)
    meta.extend(struct.pack(e + "i", 0))

    # Externals
    meta.extend(struct.pack(e + "i", len(externals)))
    for ext in externals:
        meta.extend(b"\0")  # temp_empty
        meta.extend(b"\0" * 16)  # guid
        meta.extend(struct.pack(e + "i", 0))  # type
        meta.extend(ext.encode("utf-8") + b"\0")

    # Ref types (format >= 20, empty) + user_info (empty cstr)
    meta.extend(struct.pack(e + "i", 0))
    meta.extend(b"\0")

    data_offset = max(4096, (HEADER_22 + len(meta) + 15) & ~15)
    file_size = data_offset + len(body)

    header = bytearray(HEADER_22)
    struct.pack_into(">IIII", header, 0, 0, 0, 22, 0)
    header[16] = 1 if big_endian else 0
    struct.pack_into(">IQQQ", header, 20, len(meta), file_size, data_offset, 0)

    out = bytearray(header)
    out.extend(meta)
    out.extend(b"\0" * (data_offset - len(out)))
    out.extend(body)
    return bytes(out)

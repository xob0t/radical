#!/usr/bin/env python3
"""A read-only reader for .NET BinaryFormatter files (MS-NRBF), for checking T2D's saves.

T2D saves Terminator_SaveSettings.dat (SettingsBlob) and Terminator_SaveStats.dat (StatsBlob)
with BinaryFormatter. This reads such a file into plain Python values: classes become dicts of
their members (plus "__class__"), arrays become lists, references are resolved. It implements
the record types of the MS-NRBF specification that serialized classes of primitives, strings and
arrays use; anything else stops with an error naming the record.

  python -I tools/coverage/nrbf.py <file.dat> [member ...]     # prints the members, or all
"""

import json
import struct
import sys

PRIM = {1: "?", 2: "B", 3: "c", 6: "d", 7: "h", 8: "i", 9: "q", 10: "b", 11: "f", 12: "q", 13: "q", 14: "H",
        15: "I", 16: "Q"}


class Ref:
    def __init__(self, id_):
        self.id = id_


class Reader:
    def __init__(self, data):
        self.d = data
        self.p = 0
        self.objects = {}
        self.classes = {}  # metadata id -> (name, member names, member types, additional infos)

    def u8(self):
        v = self.d[self.p]
        self.p += 1
        return v

    def i32(self):
        v = struct.unpack_from("<i", self.d, self.p)[0]
        self.p += 4
        return v

    def string(self):
        n, shift = 0, 0
        while True:
            b = self.u8()
            n |= (b & 0x7F) << shift
            shift += 7
            if not b & 0x80:
                break
        s = self.d[self.p:self.p + n].decode("utf-8")
        self.p += n
        return s

    def prim(self, t):
        if t == 18:
            return self.string()
        if t == 5:
            return self.string()  # Decimal as its string
        if t == 3:
            v = self.d[self.p:self.p + 1].decode("utf-8", "replace")
            self.p += 1
            return v
        fmt = "<" + PRIM[t]
        v = struct.unpack_from(fmt, self.d, self.p)[0]
        self.p += struct.calcsize(fmt)
        return v

    def member_type_info(self, count):
        types = [self.u8() for _ in range(count)]
        infos = []
        for t in types:
            if t in (0, 7):
                infos.append(self.u8())
            elif t == 3:
                infos.append(self.string())
            elif t == 4:
                infos.append((self.string(), self.i32()))
            else:
                infos.append(None)
        return types, infos

    def class_values(self, oid, name, names, types, infos):
        obj = {"__class__": name}
        self.objects[oid] = obj
        for n, t, info in zip(names, types, infos):
            obj[n] = self.prim(info) if t == 0 else self.record()
        return obj

    def nulls(self, count):
        return [None] * count

    def array_elements(self, count, read_one):
        out = []
        while len(out) < count:
            v = read_one()
            if isinstance(v, _Nulls):
                out.extend([None] * v.n)
            else:
                out.append(v)
        return out

    def record(self):
        rt = self.u8()
        if rt == 0:  # SerializedStreamHeader
            self.root = self.i32()
            self.i32(); self.i32(); self.i32()
            return self.record()
        if rt == 12:  # BinaryLibrary
            self.i32(); self.string()
            return self.record()
        if rt in (4, 5):  # (System)ClassWithMembersAndTypes
            oid = self.i32()
            name = self.string()
            count = self.i32()
            names = [self.string() for _ in range(count)]
            types, infos = self.member_type_info(count)
            if rt == 5:
                self.i32()  # library id
            self.classes[oid] = (name, names, types, infos)
            return self.class_values(oid, name, names, types, infos)
        if rt == 1:  # ClassWithId
            oid = self.i32()
            meta = self.i32()
            return self.class_values(oid, *self.classes[meta])
        if rt == 6:  # BinaryObjectString
            oid = self.i32()
            s = self.string()
            self.objects[oid] = s
            return s
        if rt == 9:  # MemberReference
            return Ref(self.i32())
        if rt == 10:  # ObjectNull
            return None
        if rt == 13:
            return _Nulls(self.u8())
        if rt == 14:
            return _Nulls(self.i32())
        if rt == 8:  # MemberPrimitiveTyped
            return self.prim(self.u8())
        if rt == 15:  # ArraySinglePrimitive
            oid, n, t = self.i32(), self.i32(), self.u8()
            arr = [self.prim(t) for _ in range(n)]
            self.objects[oid] = arr
            return arr
        if rt in (16, 17):  # ArraySingleObject / ArraySingleString
            oid, n = self.i32(), self.i32()
            arr = []
            self.objects[oid] = arr
            arr.extend(self.array_elements(n, self.record))
            return arr
        if rt == 7:  # BinaryArray
            oid = self.i32()
            kind = self.u8()
            rank = self.i32()
            lengths = [self.i32() for _ in range(rank)]
            if kind in (3, 4, 5):
                [self.i32() for _ in range(rank)]
            types, infos = self.member_type_info(1)
            total = 1
            for n in lengths:
                total *= n
            arr = []
            self.objects[oid] = arr
            if types[0] == 0:
                arr.extend(self.prim(infos[0]) for _ in range(total))
            else:
                arr.extend(self.array_elements(total, self.record))
            return arr
        if rt == 11:  # MessageEnd
            return _End()
        raise ValueError(f"NRBF record type {rt} at offset {self.p - 1} is not supported")

    def resolve(self, v, seen=None):
        if isinstance(v, Ref):
            return self.resolve(self.objects.get(v.id), seen)
        if isinstance(v, dict):
            for k in list(v):
                v[k] = self.resolve(v[k], seen)
        elif isinstance(v, list):
            for i in range(len(v)):
                v[i] = self.resolve(v[i], seen)
        return v


class _Nulls:
    def __init__(self, n):
        self.n = n


class _End:
    pass


def load(path):
    with open(path, "rb") as f:
        r = Reader(f.read())
    first = None
    while True:
        v = r.record()
        if isinstance(v, _End):
            break
        if first is None:
            first = v
    root = r.objects.get(getattr(r, "root", None), first)
    for obj in list(r.objects.values()):
        r.resolve(obj)
    return root


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    root = load(sys.argv[1])
    if len(sys.argv) > 2:
        root = {k: root.get(k) for k in sys.argv[2:]}
    print(json.dumps(root, indent=1, default=str))
    return 0


if __name__ == "__main__":
    sys.exit(main())

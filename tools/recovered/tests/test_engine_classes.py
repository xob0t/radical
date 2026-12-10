"""engine_classes.py: the engine classes a game's data holds, from its serialized files' class tables, named as
runtime/assets/assets.cpp's engine_class_spec names them."""
import re
import struct
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
sys.path.insert(0, str(HERE))
import engine_classes as ec  # noqa: E402
import persistent_calls as pc  # noqa: E402
from test_persistent_calls import monobehaviour, serialized_file  # noqa: E402


def old_format_file(version, objects, type_trees=False):
    """A serialized file of format `version` (15 to 22): objects is [(path id, class id, script, bytes)], `script` the
    index of a MonoBehaviour's script (its own type-table entry) or None. The type table and object table follow
    the format's layout: before 16 a script's type is a negative class ID and the object table names types by class
    ID (with its own class, script index and stripped flag); 16 adds the stripped flag to the type table, 17 the
    script type index."""
    types = []  # (class id as the table has it, script index)
    for _, cid, script, _ in objects:
        key = (-1 - script if version < 16 else cid, script if script is not None else -1) if cid == 114 else (cid, -1)
        if key not in types:
            types.append(key)
    meta = b"5.3.4f1\0" + struct.pack("<I", 5) + (b"\1" if type_trees else b"\0")
    meta += struct.pack("<i", len(types))
    for cid, script in types:
        meta += struct.pack("<i", cid)
        if version >= 16:
            meta += b"\0"
        if version >= 17:
            meta += struct.pack("<h", script)
        if (version >= 16 and cid == 114) or (version < 16 and cid < 0):
            meta += b"\x11" * 16
        meta += b"\x22" * 16
        if type_trees:
            meta += struct.pack("<ii", 1, 4) + b"\0" * (32 if version >= 19 else 24) + b"abc\0"
            if version >= 21:
                meta += struct.pack("<ii", 1, 7)
    data, starts = b"", []
    for _, _, _, body in objects:
        data += b"\0" * ((-len(data)) % 8)
        starts.append(len(data))
        data += body
    head = 48 if version >= 22 else 20
    meta += struct.pack("<i", len(objects))
    for (path_id, cid, script, body), start in zip(objects, starts):
        meta += b"\0" * ((-(head + len(meta))) % 4)
        meta += struct.pack("<q", path_id) + struct.pack("<q" if version >= 22 else "<I", start)
        key = (-1 - script if version < 16 else cid, script if script is not None else -1) if cid == 114 else (cid, -1)
        meta += struct.pack("<Ii", len(body), key[0] if version < 16 else types.index(key))
        if version < 16:
            meta += struct.pack("<H", cid)
        if version < 17:
            meta += struct.pack("<h", script if script is not None else -1)
        if version in (15, 16):
            meta += b"\0"
    meta += struct.pack("<i", 0)  # script types
    meta += struct.pack("<i", 0)  # externals
    if version >= 20:
        meta += struct.pack("<i", 0)  # ref types
    meta += b"\0"  # user info
    data_offset = head + len(meta)
    data_offset += (-data_offset) % 16
    if version >= 22:
        header = struct.pack(">IIII", 0, 0, version, 0) + b"\0\0\0\0" + struct.pack(
            ">IQQQ", len(meta), data_offset + len(data), data_offset, 0)
    else:
        header = struct.pack(">IIII", len(meta), data_offset + len(data), version, data_offset) + b"\0\0\0\0"
    return (header + meta).ljust(data_offset, b"\0") + data

ROOT = HERE.parents[2]


class EngineClasses(unittest.TestCase):
    def test_table_matches_runtime(self):
        """ENGINE_CLASSES is engine_class_spec, case for case."""
        src = (ROOT / "runtime" / "assets" / "assets.cpp").read_text(encoding="utf-8")
        body = src[src.index("EngineClassSpec engine_class_spec(int32_t id)"):]
        body = body[:body.index("default:")]
        cpp = {int(i): f"{ns}.{name}" for i, ns, name in
               re.findall(r'case (\d+): return \{"([^"]+)", "([^"]+)"\};', body)}
        self.assertTrue(cpp)
        self.assertEqual(cpp, ec.ENGINE_CLASSES)

    def test_scan(self):
        with tempfile.TemporaryDirectory() as d:
            d = Path(d)
            # A scene with a particle system (198, 199) and a script; shared assets with a light (108) and a class
            # Radical makes no object for (a NavMeshData, 238).
            (d / "level0").write_bytes(serialized_file([
                (1, 198, b"\0" * 8), (2, 199, b"\0" * 8), (3, 114, monobehaviour((0, 9))),
            ]))
            (d / "sharedassets0.assets").write_bytes(serialized_file([(1, 108, b"\0" * 8), (2, 238, b"\0" * 8)]))
            (d / "sharedassets0.assets.resS").write_bytes(b"not a serialized file")
            (d / "level1").write_bytes(b"\0" * 8)
            names, unreadable = ec.scan(d)
            self.assertEqual(names, ["UnityEngine.Light", "UnityEngine.MonoBehaviour", "UnityEngine.ParticleSystem",
                                     "UnityEngine.ParticleSystemRenderer"])
            self.assertEqual([f for f, _ in unreadable], ["level1"])
            out = d / "engine-classes.txt"
            ec.write_list(names, out)
            self.assertEqual(out.read_text(encoding="utf-8").splitlines(), names)

    def test_formats(self):
        """Each format's type table (stripped flag from 16, script type index from 17, scripts as negative class IDs
        before 16) and object table, with and without type trees: the class list and the objects' classes."""
        objects = [(1, 198, None, b"\0" * 8), (2, 114, 0, b"\0" * 12), (3, 114, 1, b"\0" * 12),
                   (4, 108, None, b"\0" * 8), (5, 199, None, b"\0" * 8)]
        with tempfile.TemporaryDirectory() as d:
            for version in (15, 16, 17, 19, 21, 22):
                for trees in (False, True):
                    with self.subTest(version=version, type_trees=trees):
                        f = Path(d) / f"level{version}{int(trees)}"
                        f.write_bytes(old_format_file(version, objects, trees))
                        self.assertEqual(sorted(set(ec.class_ids(f))), [108, 114, 198, 199])
                        sf = pc.SerializedFile(f)
                        self.assertEqual({k: v[2] for k, v in sf.objects.items()},
                                         {1: 198, 2: 114, 3: 114, 4: 108, 5: 199})
                        self.assertEqual(sf.objects[3][1], 12)


if __name__ == "__main__":
    unittest.main()

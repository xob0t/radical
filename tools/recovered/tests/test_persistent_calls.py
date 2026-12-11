"""persistent_calls.py: a UnityEvent's persistent calls found in a serialized file's bytes, each kept on its target
object's own type (a MonoBehaviour's MonoScript class, across files too), a targetless call on the type it names, a
call without a type name (data upgraded from an older Unity) on its target's type, and bytes shaped like a call with
neither a type name nor an object at its target ignored."""
import struct
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
import persistent_calls as pc  # noqa: E402


def s(text):
    """An aligned Unity string."""
    b = text.encode("utf-8")
    out = struct.pack("<i", len(b)) + b
    return out + b"\0" * ((-len(out)) % 4)


def pptr(file_id, path_id):
    return struct.pack("<iq", file_id, path_id)


def call(target, type_name, method, mode=1, arg_type="", string_arg=""):
    return (pptr(*target) + s(type_name) + s(method) + struct.pack("<i", mode)
            + pptr(0, 0) + s(arg_type) + struct.pack("<if", 0, 0.0) + s(string_arg) + b"\0\0\0\0"
            + struct.pack("<i", 2))


def monoscript(class_name, namespace, assembly):
    return s(class_name) + struct.pack("<i", 0) + b"\0" * 16 + s(class_name) + s(namespace) + s(assembly)


def monobehaviour(script, body=b""):
    return pptr(0, 1) + b"\1\0\0\0" + pptr(*script) + s("") + body


def serialized_file(objects, externals=()):
    """A format-22 file without type trees: objects is [(path id, class id, bytes)]."""
    classes = sorted({c for _, c, _ in objects})
    meta = b"6000.3.23f1\0" + struct.pack("<I", 19) + b"\0"  # version, platform, no type trees
    meta += struct.pack("<i", len(classes))
    for c in classes:
        meta += struct.pack("<ib", c, 0) + struct.pack("<h", 0 if c == pc.MONO_BEHAVIOUR else -1)
        if c == pc.MONO_BEHAVIOUR:
            meta += b"\0" * 16
        meta += b"\0" * 16
    meta += struct.pack("<i", len(objects))
    data, starts = b"", []
    for _, _, body in objects:
        data += b"\0" * ((-len(data)) % 8)
        starts.append(len(data))
        data += body
    for (path_id, class_id, body), start in zip(objects, starts):
        meta += b"\0" * ((-(48 + len(meta))) % 4)
        meta += struct.pack("<qqIi", path_id, start, len(body), classes.index(class_id))
    meta += struct.pack("<i", 0)  # script types
    meta += struct.pack("<i", len(externals))
    for name in externals:
        meta += b"\0" + b"\0" * 16 + struct.pack("<i", 0) + name.encode() + b"\0"
    meta += struct.pack("<i", 0) + b"\0"  # ref types, user info
    data_offset = 48 + len(meta)
    data_offset += (-data_offset) % 16
    header = struct.pack(">IIII", 0, 0, 22, 0) + b"\0\0\0\0" + struct.pack(">IQQQ", len(meta), data_offset + len(data),
                                                                           data_offset, 0)
    return (header + meta).ljust(data_offset, b"\0") + data


class PersistentCalls(unittest.TestCase):
    def test_scan(self):
        with tempfile.TemporaryDirectory() as d:
            d = Path(d)
            # sharedassets0.assets: the scripts, and a button whose class is a subclass of the type its call names.
            (d / "sharedassets0.assets").write_bytes(serialized_file([
                (10, pc.MONO_SCRIPT, monoscript("MenuButton", "Game.UI", "Assembly-CSharp.dll")),
                (11, pc.MONO_SCRIPT, monoscript("Door", "", "Assembly-CSharp.dll")),
                (12, pc.MONO_BEHAVIOUR, monobehaviour((0, 10))),
            ]))
            event = struct.pack("<i", 5)  # m_Calls
            # On a door in this file, by its own class.
            event += call((0, 20), "Door, Assembly-CSharp", "Open", mode=6)
            # On the button in the other file, named by its base (the editor picked the method there).
            event += call((1, 12), "UnityEngine.UI.Selectable, UnityEngine.UI", "Select")
            # A static method, no target; and a generic name cut short, with a target, which wins.
            event += call((0, 0), "Game.Hooks, Assembly-CSharp", "Fire", mode=5, string_arg="boom")
            event += call((0, 20), "GameFlagBase`1[[System.Boolean, mscorlib", "SetValue", mode=6)
            # An Object-mode call whose argument type lives in another module.
            event += call((0, 20), "Door, Assembly-CSharp", "SetAsset", mode=2,
                          arg_type="UnityEngine.Playables.PlayableAsset, UnityEngine.CoreModule")
            # Data upgraded from a Unity older than m_TargetAssemblyTypeName (2020.2): no type name, a real target.
            event2 = struct.pack("<i", 2)
            event2 += call((0, 20), "", "Close")
            event2 += call((1, 12), "", "SetSelected", mode=2, arg_type="UnityEngine.GameObject, UnityEngine")
            decoy = call((0, 7), "", "LooksLikeACall")  # no type name, and no object at its target: another structure
            decoy += call((0, 0), "", "NoTargetEither")
            decoy += call((0, 22), "", "AnAssetName", mode=0)  # EventDefined on an engine object: another structure
            decoy += struct.pack("<i", 3) + call((0, 20), "", "NotAWholeArray")  # a count of 3, one call
            (d / "level0").write_bytes(serialized_file([
                (20, pc.MONO_BEHAVIOUR, monobehaviour((1, 11))),
                (21, pc.MONO_BEHAVIOUR, monobehaviour((1, 11), event + decoy + event2)),
                (22, 150, b"\0" * 16),  # PreloadData
            ], externals=["sharedassets0.assets"]))
            (d / "level0.resS").write_bytes(call((0, 0), "Never, Read", "Streams"))

            targets, unresolved = pc.scan(d)
            self.assertEqual(unresolved, [])
            self.assertEqual(sorted(targets), [
                ("Assembly-CSharp", "Door", "Close"),
                ("Assembly-CSharp", "Door", "Open"),
                ("Assembly-CSharp", "Door", "SetAsset"),
                ("Assembly-CSharp", "Door", "SetValue"),
                ("Assembly-CSharp", "Game.Hooks", "Fire"),
                ("Assembly-CSharp", "Game.UI.MenuButton", "Select"),
                ("Assembly-CSharp", "Game.UI.MenuButton", "SetSelected"),
                ("UnityEngine.UI", "UnityEngine.UI.Selectable", "Select"),
            ])
            self.assertEqual(targets[("Assembly-CSharp", "Game.UI.MenuButton", "SetSelected")]["arg_types"],
                             {"UnityEngine.GameObject, UnityEngine"})
            self.assertEqual(targets[("Assembly-CSharp", "Door", "Open")]["modes"], {"Bool"})
            self.assertEqual(targets[("Assembly-CSharp", "Door", "Open")]["arg_types"], set())
            self.assertEqual(targets[("Assembly-CSharp", "Door", "SetAsset")]["arg_types"],
                             {"UnityEngine.Playables.PlayableAsset, UnityEngine.CoreModule"})
            self.assertEqual(targets[("Assembly-CSharp", "Game.Hooks", "Fire")]["modes"], {"String"})

            tsv = d / "out.tsv"
            pc.write_tsv(targets, tsv)
            rows = [ln.split("\t") for ln in tsv.read_text(encoding="utf-8").splitlines() if not ln.startswith("#")]
            self.assertIn(["Assembly-CSharp", "Game.UI.MenuButton", "Select", "Void", ""], rows)
            self.assertIn(["Assembly-CSharp", "Door", "SetAsset", "Object",
                           "UnityEngine.Playables.PlayableAsset, UnityEngine.CoreModule"], rows)
            self.assertEqual(len(rows), 8)
            self.assertIsNone(pc.uses_ui_toolkit(d))

    def test_uses_ui_toolkit_detects_monoscript(self):
        with tempfile.TemporaryDirectory() as d:
            d = Path(d)
            # Idle UnityEngine.UI interop MonoScripts (which Unity 6 writes into globalgamemanagers.assets for every
            # UGUI game) must NOT trigger keeping UI Toolkit unless a MonoBehaviour actually instantiates one.
            (d / "globalgamemanagers.assets").write_bytes(serialized_file([
                (10, pc.MONO_SCRIPT, monoscript("WorldDocumentRaycaster", "UnityEngine.UIElements", "UnityEngine.UI.dll")),
                (11, pc.MONO_SCRIPT, monoscript("UIToolkitInteroperabilityBridge", "UnityEngine.UIElements", "UnityEngine.UI.dll")),
            ]))
            self.assertIsNone(pc.uses_ui_toolkit(d))
            # A MonoBehaviour referencing one of those interop scripts DOES keep UI Toolkit.
            (d / "level0").write_bytes(serialized_file([
                (20, pc.MONO_BEHAVIOUR, monobehaviour((1, 10))),
            ], externals=["globalgamemanagers.assets"]))
            self.assertEqual(pc.uses_ui_toolkit(d),
                             ("UnityEngine.UIElements.WorldDocumentRaycaster", "UnityEngine.UI"))
            # Any UnityEngine.UIElementsModule MonoScript (such as UIDocument) keeps UI Toolkit directly.
            (d / "level0").unlink()
            (d / "level1").write_bytes(serialized_file([
                (10, pc.MONO_SCRIPT, monoscript("UIDocument", "UnityEngine.UIElements", "UnityEngine.UIElementsModule.dll")),
            ]))
            self.assertEqual(pc.uses_ui_toolkit(d),
                             ("UnityEngine.UIElements.UIDocument", "UnityEngine.UIElementsModule"))

    def test_shape_checks(self):
        good = call((0, 5), "A.B, C", "M", mode=3)
        self.assertEqual(pc.parse_call(good, 0)["method"], "M")
        self.assertIsNone(pc.parse_call(call((0, 5), "A.B, C", "M", mode=9), 0), "a mode past Bool")
        self.assertIsNone(pc.parse_call(call((0, 5), "A.B, C", "not an identifier"), 0))
        self.assertIsNone(pc.parse_call(call((0, 5), "no assembly", "M"), 0), "a type name without its assembly")
        self.assertIsNone(pc.parse_call(good[:-4] + struct.pack("<i", 3), 0), "a call state past 2")


if __name__ == "__main__":
    unittest.main()

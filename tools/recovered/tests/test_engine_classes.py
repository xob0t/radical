"""engine_classes.py: the engine classes a game's data holds, from its serialized files' class tables, named as
runtime/assets/assets.cpp's engine_class_spec names them."""
import re
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
sys.path.insert(0, str(HERE))
import engine_classes as ec  # noqa: E402
from test_persistent_calls import monobehaviour, serialized_file  # noqa: E402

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


if __name__ == "__main__":
    unittest.main()

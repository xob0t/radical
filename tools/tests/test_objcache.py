"""tools/recovered/objcache.py: keys, fetch and store, dependency manifests and depfiles, where the cache lives, and
least-recently-used pruning that never touches anything but the cache's own files.

    python -I -m unittest discover -s tools/tests
"""

import hashlib
import importlib.util
import os
import sys
import tempfile
import time
import unittest
from pathlib import Path
from unittest import mock

sys.dont_write_bytecode = True
_spec = importlib.util.spec_from_file_location(
    "objcache", Path(__file__).resolve().parents[1] / "recovered" / "objcache.py")
objcache = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(objcache)


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


class ObjCacheTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)
        self.cache = objcache.ObjCache(self.dir / "cache", 1000)

    def tearDown(self):
        self.tmp.cleanup()

    def obj(self, name, data):
        p = self.dir / name
        p.write_bytes(data)
        return p

    def test_key_separates_parts(self):
        self.assertNotEqual(objcache.key("ab", "c"), objcache.key("a", "bc"))
        self.assertEqual(objcache.key("a", b"b"), objcache.key("a", "b"))

    def test_store_then_fetch(self):
        k = objcache.key("x")
        self.assertFalse(self.cache.fetch(k, self.dir / "out.o"))
        self.cache.store(k, self.obj("a.o", b"object"))
        self.assertTrue(self.cache.fetch(k, self.dir / "out.o"))
        self.assertEqual((self.dir / "out.o").read_bytes(), b"object")
        self.assertEqual(self.cache.hits, 1)
        self.assertEqual(self.cache.stores, 1)
        # The entry is in the cache's own marked folder, with no temporary files beside it.
        self.assertEqual(self.cache.path(k).parent.parent, self.dir / "cache" / objcache.SUBDIR)
        self.assertTrue((self.dir / "cache" / objcache.SUBDIR / objcache.MARKER).is_file())
        self.assertEqual([p.name for p in self.cache.path(k).parent.iterdir()], [self.cache.path(k).name])

    def test_store_replaces(self):
        k = objcache.key("y")
        self.cache.store(k, self.obj("a.o", b"one"))
        self.cache.store(k, self.obj("b.o", b"two"))
        self.cache.fetch(k, self.dir / "out.o")
        self.assertEqual((self.dir / "out.o").read_bytes(), b"two")

    def test_failed_rename_leaves_no_temporary(self):
        k = objcache.key("r")
        with mock.patch.object(objcache.os, "replace", side_effect=OSError("locked")):
            self.cache.store(k, self.obj("a.o", b"object"))
        self.assertEqual(self.cache.stores, 0)
        self.assertEqual(list(self.cache.path(k).parent.iterdir()), [])

    def test_foreign_folder_is_left_alone(self):
        # A folder of the cache's name that the cache didn't make (no marker, other files): nothing is written or
        # deleted there.
        d = self.dir / "cache" / objcache.SUBDIR
        d.mkdir(parents=True)
        (d / "notes.txt").write_bytes(b"x" * 5000)
        k = objcache.key("f")
        self.cache.store(k, self.obj("a.o", b"object"))
        self.assertFalse(self.cache.path(k).exists())
        self.assertEqual(self.cache.prune(), 0)
        self.assertEqual(sorted(p.name for p in d.iterdir()), ["notes.txt"])

    def test_prune_drops_least_recently_used(self):
        keys = [objcache.key(str(i)) for i in range(5)]
        for i, k in enumerate(keys):
            self.cache.store(k, self.obj(f"{i}.o", b"x" * 300))
            os.utime(self.cache.path(k), (time.time() - 100 + i, time.time() - 100 + i))
        # A fetch makes the oldest the most recent.
        self.cache.fetch(keys[0], self.dir / "out.o")
        removed = self.cache.prune()  # 1500 bytes over a 1000 cap: down to 800 at most
        left = [k for k in keys if self.cache.path(k).is_file()]
        self.assertEqual(removed, 900)
        self.assertEqual(left, [keys[0], keys[4]])

    def test_prune_touches_only_its_own_files(self):
        # Other tools' files in the configured root, in the cache's folder and in its key folders stay, however
        # old and big; only the cache's own entries go.
        k = objcache.key("own")
        newer = objcache.key("newer")
        self.cache.store(k, self.obj("a.o", b"x" * 600))
        self.cache.store(newer, self.obj("b.o", b"x" * 600))  # 1200 of its own bytes: over the 1000 cap
        d = self.dir / "cache" / objcache.SUBDIR
        old = time.time() - 10 * 86400
        others = [self.dir / "cache" / "other.o", d / "readme.o", d / k[:2] / "foo.o",
                  d / k[:2] / ("0" * 64 + ".o"),  # a cache-like name in the wrong key folder
                  d / "zz" / (k + ".o"), d / k[:2] / ".partial.tmp"]
        for f in others:
            f.parent.mkdir(parents=True, exist_ok=True)
            f.write_bytes(b"y" * 2000)
            os.utime(f, (old, old))
        os.utime(self.cache.path(k), (old + 1, old + 1))
        self.assertEqual(self.cache.prune(), 600)
        self.assertFalse(self.cache.path(k).exists())
        self.assertTrue(self.cache.path(newer).exists())
        for f in others:
            self.assertTrue(f.exists(), f)

    def test_prune_under_cap_keeps_everything(self):
        k = objcache.key("z")
        self.cache.store(k, self.obj("a.o", b"x" * 10))
        self.assertEqual(self.cache.prune(), 0)
        self.assertTrue(self.cache.path(k).is_file())

    def test_prune_removes_stale_temporaries(self):
        self.cache.store(objcache.key("m"), self.obj("a.o", b"x"))  # makes and marks the folder
        k = "ab" + "0" * 62
        d = self.dir / "cache" / objcache.SUBDIR / "ab"
        d.mkdir(parents=True, exist_ok=True)
        stale = d / f".{k}.o.1.{'a' * 32}.tmp"
        stale.write_bytes(b"partial")
        os.utime(stale, (time.time() - 2 * 86400, time.time() - 2 * 86400))
        fresh = d / f".{k}.o.1.{'b' * 32}.tmp"
        fresh.write_bytes(b"partial")
        self.cache.prune()
        self.assertFalse(stale.exists())
        self.assertTrue(fresh.exists())

    def test_manifest_matches_dependencies(self):
        base = objcache.key("unit")
        o = self.obj("a.o", b"v1")
        hashes = {"gen:a.h": "1", "radical:b.h": "2"}
        k1 = self.cache.record(base, [["gen:a.h", "1"], ["radical:b.h", "2"]], o)
        self.assertEqual(self.cache.lookup(base, hashes.get), (k1, [["gen:a.h", "1"], ["radical:b.h", "2"]]))
        # A header that changed (or is gone) here: no object.
        self.assertIsNone(self.cache.lookup(base, {"gen:a.h": "1", "radical:b.h": "3"}.get))
        self.assertIsNone(self.cache.lookup(base, {"gen:a.h": "1"}.get))
        # A second variant (the header changed, compiled again): both kept, each found by its own files.
        k2 = self.cache.record(base, [["gen:a.h", "1"], ["radical:b.h", "3"]], self.obj("b.o", b"v2"))
        self.assertNotEqual(k1, k2)
        self.assertEqual(self.cache.lookup(base, {"gen:a.h": "1", "radical:b.h": "3"}.get)[0], k2)
        self.assertEqual(self.cache.lookup(base, hashes.get)[0], k1)
        self.assertIsNone(self.cache.lookup(objcache.key("other"), hashes.get))

    def test_depfile(self):
        text = "C:/w/obj/a.o: C:/w/cpp/a.cpp C:/w/cpp/gen.h \\\n C:/w/my\\ dir/x.h C:/w/cpp/\\#odd.h\n"
        self.assertEqual(objcache.parse_depfile(text),
                         ["C:/w/cpp/a.cpp", "C:/w/cpp/gen.h", "C:/w/my dir/x.h", "C:/w/cpp/#odd.h"])
        self.assertEqual(objcache.parse_depfile("a.o:\n"), [])

    def test_deps_labels_and_hashes(self):
        gen = self.dir / "w1" / "work" / "cpp"
        repo = self.dir / "w1"
        (gen).mkdir(parents=True)
        (gen / "a.cpp").write_bytes(b"unit")
        (gen / "gen.h").write_bytes(b"types")
        (repo / "forced.h").write_bytes(b"forced")
        outside = self.obj("outside.h", b"elsewhere")
        d = objcache.Deps([("gen", gen), ("radical", repo)], sha)
        dep = self.dir / "a.d"
        dep.write_text(f"{gen / 'a.o'}: {gen / 'a.cpp'} {repo / 'forced.h'} {gen / 'gen.h'} {outside}\n".replace("\\", "/"),
                       encoding="utf-8")
        files = d.from_depfile(dep, self.dir, skip=gen / "a.cpp")
        self.assertEqual([f[0] for f in files], ["radical:forced.h", "gen:gen.h", "abs:" + outside.as_posix()])
        self.assertEqual(files[1][1], sha(gen / "gen.h"))
        # Another worktree: the same labels resolve to its own files.
        gen2 = self.dir / "w2" / "work" / "cpp"
        gen2.mkdir(parents=True)
        (gen2 / "gen.h").write_bytes(b"types")
        d2 = objcache.Deps([("gen", gen2), ("radical", self.dir / "w2")], sha)
        self.assertEqual(d2.current("gen:gen.h"), files[1][1])
        self.assertIsNone(d2.current("radical:forced.h"))  # missing there

    def test_settings(self):
        env = {"LOCALAPPDATA": str(self.dir), "XDG_CACHE_HOME": str(self.dir), "HOME": str(self.dir),
               "USERPROFILE": str(self.dir), "SPOT": str(self.dir / "spot")}
        c = objcache.from_settings(env, {})
        self.assertEqual(c.dir.name, objcache.SUBDIR)
        self.assertEqual(c.max_bytes, objcache.DEFAULT_GB * 2**30)
        c = objcache.from_settings(dict(env, RADICAL_OBJ_CACHE=str(self.dir / "x"), RADICAL_OBJ_CACHE_GB="0.5"), {})
        self.assertEqual(c.root, self.dir / "x")
        self.assertEqual(c.max_bytes, 2**29)
        c = objcache.from_settings(env, {"obj_cache": str(self.dir / "y"), "obj_cache_gb": 2})
        self.assertEqual(c.root, self.dir / "y")
        self.assertIsNone(objcache.from_settings(dict(env, RADICAL_OBJ_CACHE="off"), {}))
        # Environment variables and ~ in a configured folder.
        for where in ("%SPOT%/c", "$SPOT/c", "${SPOT}/c"):
            self.assertEqual(objcache.from_settings(env, {"obj_cache": where}).root, self.dir / "spot" / "c", where)
        self.assertEqual(objcache.from_settings(env, {"obj_cache": "~/c"}).root, self.dir / "c")
        self.assertEqual(objcache.from_settings(env, {"obj_cache": "%NOPE%/c"}).root, Path("%NOPE%/c"))


if __name__ == "__main__":
    unittest.main()

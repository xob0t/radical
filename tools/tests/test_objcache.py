"""tools/recovered/objcache.py: keys, fetch and store, where the cache lives, and least-recently-used pruning.

    python -I -m unittest discover -s tools/tests
"""

import importlib.util
import os
import sys
import tempfile
import time
import unittest
from pathlib import Path

sys.dont_write_bytecode = True
_spec = importlib.util.spec_from_file_location(
    "objcache", Path(__file__).resolve().parents[1] / "recovered" / "objcache.py")
objcache = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(objcache)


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
        # No temporary files are left beside the entry.
        self.assertEqual([p.name for p in self.cache.path(k).parent.iterdir()], [self.cache.path(k).name])

    def test_store_replaces(self):
        k = objcache.key("y")
        self.cache.store(k, self.obj("a.o", b"one"))
        self.cache.store(k, self.obj("b.o", b"two"))
        self.cache.fetch(k, self.dir / "out.o")
        self.assertEqual((self.dir / "out.o").read_bytes(), b"two")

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

    def test_prune_under_cap_keeps_everything(self):
        k = objcache.key("z")
        self.cache.store(k, self.obj("a.o", b"x" * 10))
        self.assertEqual(self.cache.prune(), 0)
        self.assertTrue(self.cache.path(k).is_file())

    def test_prune_removes_stale_temporaries(self):
        d = self.dir / "cache" / "ab"
        d.mkdir(parents=True)
        stale = d / ".abc.o.1.x.tmp"
        stale.write_bytes(b"partial")
        os.utime(stale, (time.time() - 2 * 86400, time.time() - 2 * 86400))
        fresh = d / ".abd.o.1.y.tmp"
        fresh.write_bytes(b"partial")
        self.cache.prune()
        self.assertFalse(stale.exists())
        self.assertTrue(fresh.exists())

    def test_settings(self):
        env = {"LOCALAPPDATA": str(self.dir), "XDG_CACHE_HOME": str(self.dir)}
        c = objcache.from_settings(env, {})
        self.assertIn("dn2cpp-obj", str(c.root))
        self.assertEqual(c.max_bytes, objcache.DEFAULT_GB * 2**30)
        c = objcache.from_settings(dict(env, RADICAL_OBJ_CACHE=str(self.dir / "x"), RADICAL_OBJ_CACHE_GB="0.5"), {})
        self.assertEqual(c.root, self.dir / "x")
        self.assertEqual(c.max_bytes, 2**29)
        c = objcache.from_settings(env, {"obj_cache": str(self.dir / "y"), "obj_cache_gb": 2})
        self.assertEqual(c.root, self.dir / "y")
        self.assertIsNone(objcache.from_settings(dict(env, RADICAL_OBJ_CACHE="off"), {}))


if __name__ == "__main__":
    unittest.main()

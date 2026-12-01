"""Tests for the bind check (tools/recovered/repairs/Bind.cs), which build.py runs on a game pack's assemblies against
a replacement the pack builds for one of them (docs/game-pack.md): every reference the game makes into the replaced
assembly must resolve by name and full signature. Synthetic assemblies only; no game file is read.

    python -I -m unittest discover -s tools/recovered/tests -v

A synthetic Lib (the shipped assembly's stand-in) and a Game built against it; then replacements of Lib, built
separately under the same assembly name, that keep every member, drop one, change a return type, change a field's
type, turn a virtual into a non-virtual, make an instance method or field static, make a method internal or a field
protected, seal the method the game overrides, or seal the class the game derives from. Only the first binds: Cecil
resolves all but the first four, so the bind check must look at HasThis, the field opcodes, access and finality
itself. The Game's folder also holds the original Lib,
which must not be the one bound to (the build's il folder holds Rewind's copy beside the replacement).

Everything is written under work/tests/recovered/bind.
"""

import shutil
import subprocess
import sys
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from helpers import CSC, driver, fresh  # noqa: E402

LIB = """
namespace L {
  public enum Kind { None = 0, Key = 2 }
  public struct State { public bool On; public float Value; }
  public class Control {
    public State thisState;
#if FIELD
    public int lowerDeadZone;
#elif STATICFIELD
    public static float lowerDeadZone;
#elif PROTECTEDFIELD
    protected float lowerDeadZone;
#else
    public float lowerDeadZone;
#endif
#if RETURN
    public int Value { get { return 0; } }
#else
    public float Value { get { return 0f; } }
#endif
  }
#if FINAL
  public abstract class Root {
    public virtual void Update() {}
  }
  public abstract class Set : Root {
    protected Set() {}
    public sealed override void Update() {}
#else
#if SEALED
  public sealed class Set {
    public Set() {}
#else
  public abstract class Set {
    protected Set() {}
#endif
#if NONVIRTUAL || SEALED
    public void Update() {}
#else
    public virtual void Update() {}
#endif
#endif
#if STATICMETHOD
    public static string Save() { return ""; }
#elif INTERNAL
    internal string Save() { return ""; }
#elif !MISSING
    public string Save() { return ""; }
#endif
    public static T Make<T>() where T : new() { return new T(); }
  }
#if CLASS_IFACE
  public class IListener { public virtual void OnTick(int n) {} }
#elif INTERNAL_IFACE
  internal interface IListener { void OnTick(int n); }
#else
  public interface IListener {
    void OnTick(int n);
#if EXTRA_IFACE_METHOD
    void OnStop();
#endif
  }
#endif
  public interface IBox<T> {
#if BAD_EXPLICIT_IFACE
    void Put(long value);
#else
    void Put(T value);
#endif
  }
}
"""

GAME = """
namespace G {
  public class Actions : L.Set, L.IListener, L.IBox<int> {
    public override void Update() {}
    public void OnTick(int n) {}
    void L.IBox<int>.Put(int value) {}
    public float Read(L.Control c) { return c.Value + c.lowerDeadZone + (c.thisState.On ? 1 : 0); }
    public string Store() { return Save(); }
    public L.State Fresh() { return L.Set.Make<L.State>(); }
    public L.Kind K() { return L.Kind.Key; }
  }
}
"""


class BindCheck(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.exe = driver()
        if not cls.exe:
            raise unittest.SkipTest("RecoveredRepairs.exe isn't built (build.py tools)")
        cls.dir = fresh("bind")
        (cls.dir / "Lib.cs").write_text(LIB, encoding="utf-8")
        (cls.dir / "Game.cs").write_text(GAME, encoding="utf-8")
        game = cls.dir / "game"
        game.mkdir()
        cls.csc(game / "Lib.dll", cls.dir / "Lib.cs")
        cls.csc(game / "Game.dll", cls.dir / "Game.cs", f"-r:{game / 'Lib.dll'}")
        for variant in ("same", "MISSING", "RETURN", "FIELD", "NONVIRTUAL", "STATICMETHOD", "STATICFIELD", "INTERNAL",
                        "PROTECTEDFIELD", "FINAL", "SEALED", "CLASS_IFACE", "INTERNAL_IFACE", "EXTRA_IFACE_METHOD",
                        "BAD_EXPLICIT_IFACE"):
            d = cls.dir / variant
            d.mkdir()
            cls.csc(d / "Lib.dll", cls.dir / "Lib.cs", *([] if variant == "same" else [f"-define:{variant}"]))

    @classmethod
    def csc(cls, out, src, *extra):
        r = subprocess.run([str(CSC), "-nologo", "-target:library", f"-out:{out}", *extra, str(src)],
                           capture_output=True, text=True)
        assert r.returncode == 0, r.stdout

    def bind(self, variant):
        r = subprocess.run([str(self.exe), "bind", str(self.dir / "game" / "Game.dll"), "Lib", str(self.dir / variant)],
                           capture_output=True, text=True, timeout=60)
        return r.returncode, r.stdout

    def test_same_binds(self):
        rc, out = self.bind("same")
        self.assertEqual(rc, 0, out)
        self.assertIn("0 unresolved", out)
        self.assertIn(str(Path("same") / "Lib.dll"), out)  # bound to the replacement, not the game folder's Lib

    def test_missing_method(self):
        rc, out = self.bind("MISSING")
        self.assertEqual(rc, 1, out)
        self.assertIn("UNRESOLVED method System.String L.Set::Save()", out)

    def test_return_type(self):
        rc, out = self.bind("RETURN")
        self.assertEqual(rc, 1, out)
        self.assertIn("UNRESOLVED method System.Single L.Control::get_Value()", out)

    def test_field_type(self):
        rc, out = self.bind("FIELD")
        self.assertEqual(rc, 1, out)
        self.assertIn("UNRESOLVED field System.Single L.Control::lowerDeadZone", out)

    def test_override_needs_virtual(self):
        rc, out = self.bind("NONVIRTUAL")
        self.assertEqual(rc, 1, out)
        self.assertIn("UNRESOLVED override", out)

    def test_instance_call_to_static_method(self):
        rc, out = self.bind("STATICMETHOD")
        self.assertEqual(rc, 1, out)
        self.assertIn("UNRESOLVED method System.String L.Set::Save() (the reference is instance", out)

    def test_instance_field_made_static(self):
        rc, out = self.bind("STATICFIELD")
        self.assertEqual(rc, 1, out)
        self.assertIn("UNRESOLVED field System.Single L.Control::lowerDeadZone: ldfld on a static field", out)

    def test_internal_method(self):
        rc, out = self.bind("INTERNAL")
        self.assertEqual(rc, 1, out)
        self.assertIn("UNRESOLVED method System.String L.Set::Save(): not accessible", out)

    def test_protected_field_from_another_type(self):
        rc, out = self.bind("PROTECTEDFIELD")
        self.assertEqual(rc, 1, out)
        self.assertIn("UNRESOLVED field System.Single L.Control::lowerDeadZone: not accessible", out)

    def test_final_override_target(self):
        rc, out = self.bind("FINAL")
        self.assertEqual(rc, 1, out)
        self.assertIn("UNRESOLVED override System.Void G.Actions::Update() (System.Void L.Set::Update() is final)", out)

    def test_sealed_base(self):
        rc, out = self.bind("SEALED")
        self.assertEqual(rc, 1, out)
        self.assertIn("UNRESOLVED type G.Actions derives from the sealed L.Set", out)

    def test_interface_turned_into_class(self):
        rc, out = self.bind("CLASS_IFACE")
        self.assertEqual(rc, 1, out)
        self.assertIn("UNRESOLVED type G.Actions implements non-interface L.IListener", out)

    def test_internal_interface(self):
        rc, out = self.bind("INTERNAL_IFACE")
        self.assertEqual(rc, 1, out)
        self.assertIn("UNRESOLVED type G.Actions implements inaccessible interface L.IListener", out)

    def test_unimplemented_interface_method(self):
        rc, out = self.bind("EXTRA_IFACE_METHOD")
        self.assertEqual(rc, 1, out)
        self.assertIn("UNRESOLVED interface L.IListener::OnStop not implemented by G.Actions", out)

    def test_bad_explicit_interface_override(self):
        rc, out = self.bind("BAD_EXPLICIT_IFACE")
        self.assertEqual(rc, 1, out)
        self.assertIn("UNRESOLVED", out)


if __name__ == "__main__":
    unittest.main()

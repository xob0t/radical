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
from helpers import BIN, CSC, driver, fresh  # noqa: E402

LIB = """
#if INTERNAL_IFACE_IVT
[assembly: System.Runtime.CompilerServices.InternalsVisibleTo("Game")]
#endif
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
#elif INTERNAL_IFACE || INTERNAL_IFACE_IVT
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
  public abstract class BaseActions : L.IListener {
    public void OnTick(int n) {}
  }
  public class SubActions : BaseActions {
  }
}
"""

ADD_DIM_TOOL = """
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;

static class AddDim {
  static void Main(string[] args) {
    var asm = AssemblyDefinition.ReadAssembly(args[0], new ReaderParameters { InMemory = true });
    var iface = asm.MainModule.GetType("L.IListener");
    var m = new MethodDefinition("DefaultHelper",
        MethodAttributes.Public | MethodAttributes.Virtual | MethodAttributes.HideBySig | MethodAttributes.NewSlot,
        asm.MainModule.TypeSystem.Void);
    var il = m.Body.GetILProcessor();
    il.Append(il.Create(OpCodes.Ret));
    iface.Methods.Add(m);
    asm.Write(args[1]);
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
                        "PROTECTEDFIELD", "FINAL", "SEALED", "CLASS_IFACE", "INTERNAL_IFACE", "INTERNAL_IFACE_IVT",
                        "EXTRA_IFACE_METHOD", "BAD_EXPLICIT_IFACE"):
            d = cls.dir / variant
            d.mkdir()
            cls.csc(d / "Lib.dll", cls.dir / "Lib.cs", *([] if variant == "same" else [f"-define:{variant}"]))
        # Create DIM variant: same/Lib.dll with a concrete default interface method (body, !IsAbstract) added via Cecil.
        cecil = BIN / "Mono.Cecil.dll"
        dim_dir = cls.dir / "DIM"
        dim_dir.mkdir()
        (cls.dir / "AddDim.cs").write_text(ADD_DIM_TOOL, encoding="utf-8")
        tool_dir = cls.dir / "dimtool"
        tool_dir.mkdir()
        shutil.copy2(cecil, tool_dir / "Mono.Cecil.dll")
        r = subprocess.run([str(CSC), "-nologo", "-target:exe", f"-out:{tool_dir / 'AddDim.exe'}",
                            f"-r:{cecil}", str(cls.dir / "AddDim.cs")], capture_output=True, text=True)
        assert r.returncode == 0, r.stdout
        r = subprocess.run([str(tool_dir / "AddDim.exe"), str(cls.dir / "same" / "Lib.dll"),
                            str(dim_dir / "Lib.dll")], capture_output=True, text=True)
        assert r.returncode == 0, r.stdout + r.stderr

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

    def test_default_interface_method_with_body_binds(self):
        """Finding 8: a default interface method that has a body (!IsAbstract) does not fail binding."""
        rc, out = self.bind("DIM")
        self.assertEqual(rc, 0, out)
        self.assertIn("0 unresolved", out)

    def test_internal_interface_with_internals_visible_to_binds(self):
        """Finding 8: an internal interface exposed via InternalsVisibleTo is accepted."""
        rc, out = self.bind("INTERNAL_IFACE_IVT")
        self.assertEqual(rc, 0, out)
        self.assertIn("0 unresolved", out)

    def test_abstract_base_inherited_interface_unimplemented_refused(self):
        """Finding 8: an abstract member added to an interface inherited through an abstract base must fail on
        the concrete subclass."""
        rc, out = self.bind("EXTRA_IFACE_METHOD")
        self.assertEqual(rc, 1, out)
        self.assertIn("UNRESOLVED interface L.IListener::OnStop not implemented by G.SubActions", out)

    def test_same_typename_distinct_assemblies_refused(self):
        """Finding 8: signature matching includes assembly identity, so identical type names from distinct
        assemblies do not match."""
        dup = self.dir / "dup-asm"
        (dup / "game").mkdir(parents=True)
        (dup / "repl").mkdir(parents=True)
        (dup / "Token.cs").write_text("namespace Shared { public class Token {} }\n", encoding="utf-8")
        (dup / "LibDup.cs").write_text(
            "namespace L {\n"
            "  public interface IDup { void Handle(Shared.Token t); }\n"
            "  public abstract class DupBase { public virtual void Over(Shared.Token t) {} }\n"
            "}\n", encoding="utf-8")
        (dup / "GameDup.cs").write_text(
            "namespace G {\n"
            "  public class Impl : L.DupBase, L.IDup {\n"
            "    public void Handle(Shared.Token t) {}\n"
            "    public override void Over(Shared.Token t) {}\n"
            "  }\n"
            "}\n", encoding="utf-8")
        self.csc(dup / "game" / "TypeA.dll", dup / "Token.cs")
        self.csc(dup / "repl" / "TypeB.dll", dup / "Token.cs")
        self.csc(dup / "game" / "LibDup.dll", dup / "LibDup.cs", f"-r:{dup / 'game' / 'TypeA.dll'}")
        self.csc(dup / "game" / "GameDup.dll", dup / "GameDup.cs",
                 f"-r:{dup / 'game' / 'TypeA.dll'}", f"-r:{dup / 'game' / 'LibDup.dll'}")
        self.csc(dup / "repl" / "LibDup.dll", dup / "LibDup.cs", f"-r:{dup / 'repl' / 'TypeB.dll'}")
        r = subprocess.run([str(self.exe), "bind", str(dup / "game" / "GameDup.dll"), "LibDup", str(dup / "repl")],
                           capture_output=True, text=True, timeout=60)
        self.assertEqual(r.returncode, 1, r.stdout)
        self.assertIn("UNRESOLVED interface L.IDup::Handle not implemented by G.Impl", r.stdout)
        self.assertIn("UNRESOLVED override System.Void G.Impl::Over(Shared.Token)", r.stdout)

    def test_unrelated_missing_base_assembly_binds(self):
        """A base class or interface in an unrelated assembly missing from the search path must not crash Bind;
        lazy resolution succeeds when the missing assembly cannot affect the replacement check."""
        d = self.dir / "missing-unrelated"
        (d / "ext").mkdir(parents=True)
        (d / "game").mkdir(parents=True)
        (d / "ext" / "MissingBase.cs").write_text(
            "namespace Ext {\n"
            "  public class ExternalBase { public virtual void Ping() {} }\n"
            "  public interface IExternal { void Touch(); }\n"
            "}\n", encoding="utf-8")
        (d / "GameExt.cs").write_text(
            "namespace G {\n"
            "  public class UnrelatedWidget : Ext.ExternalBase, Ext.IExternal {\n"
            "    public void Touch() {}\n"
            "  }\n"
            "  public class HybridListener : Ext.ExternalBase, L.IListener {\n"
            "    public void OnTick(int n) {}\n"
            "    public float Read(L.Control c) { return c.Value; }\n"
            "  }\n"
            "}\n", encoding="utf-8")
        self.csc(d / "ext" / "MissingBase.dll", d / "ext" / "MissingBase.cs")
        self.csc(d / "game" / "GameExt.dll", d / "GameExt.cs",
                 f"-r:{d / 'ext' / 'MissingBase.dll'}", f"-r:{self.dir / 'game' / 'Lib.dll'}")
        # MissingBase.dll is intentionally NOT in d/game or self.dir/same.
        r = subprocess.run([str(self.exe), "bind", str(d / "game" / "GameExt.dll"), "Lib", str(self.dir / "same")],
                           capture_output=True, text=True, timeout=60)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(r.stderr, "")
        self.assertIn("0 unresolved", r.stdout)

    def test_missing_base_needed_for_interface_check_reports_missing_assembly(self):
        """When an unresolvable base assembly IS needed to decide whether a concrete type inherits an implementation
        of a target interface method, Bind fails cleanly with a message naming the missing assembly."""
        d = self.dir / "missing-needed-iface"
        (d / "ext").mkdir(parents=True)
        (d / "game").mkdir(parents=True)
        (d / "ext" / "MissingProvider.cs").write_text(
            "namespace Ext {\n"
            "  public class ProviderBase { public virtual void OnTick(int n) {} }\n"
            "}\n", encoding="utf-8")
        (d / "GameNeed.cs").write_text(
            "namespace G {\n"
            "  public class NeedsBase : Ext.ProviderBase, L.IListener {}\n"
            "}\n", encoding="utf-8")
        self.csc(d / "ext" / "MissingProvider.dll", d / "ext" / "MissingProvider.cs")
        self.csc(d / "game" / "GameNeed.dll", d / "GameNeed.cs",
                 f"-r:{d / 'ext' / 'MissingProvider.dll'}", f"-r:{self.dir / 'game' / 'Lib.dll'}")
        r = subprocess.run([str(self.exe), "bind", str(d / "game" / "GameNeed.dll"), "Lib", str(self.dir / "same")],
                           capture_output=True, text=True, timeout=60)
        self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
        self.assertNotIn("Unhandled Exception", r.stderr)
        self.assertIn("UNRESOLVED interface L.IListener::OnTick on G.NeedsBase", r.stdout)
        self.assertIn("MissingProvider", r.stdout)

    def test_missing_base_needed_for_override_and_protected_access_reports_missing_assembly(self):
        """When an unresolvable base assembly IS needed to decide a base override (FindVirtual) or protected member
        accessibility (Derives), Bind fails cleanly naming the missing assembly instead of crashing."""
        # Case 1: FindVirtual needs missing base assembly of a replacement class.
        d = self.dir / "missing-needed-virt"
        (d / "ext").mkdir(parents=True)
        (d / "game").mkdir(parents=True)
        (d / "repl").mkdir(parents=True)
        (d / "ext" / "MissingRoot.cs").write_text(
            "namespace Ext {\n"
            "  public abstract class RootBase { public virtual void Extra() {} }\n"
            "}\n", encoding="utf-8")
        (d / "LibVirt.cs").write_text(
            "namespace L {\n"
            "  public abstract class BaseSet : Ext.RootBase {}\n"
            "}\n", encoding="utf-8")
        (d / "GameVirt.cs").write_text(
            "namespace G {\n"
            "  public class Child : L.BaseSet {\n"
            "    public override void Extra() {}\n"
            "  }\n"
            "}\n", encoding="utf-8")
        self.csc(d / "ext" / "MissingRoot.dll", d / "ext" / "MissingRoot.cs")
        self.csc(d / "game" / "LibVirt.dll", d / "LibVirt.cs", f"-r:{d / 'ext' / 'MissingRoot.dll'}")
        self.csc(d / "repl" / "LibVirt.dll", d / "LibVirt.cs", f"-r:{d / 'ext' / 'MissingRoot.dll'}")
        self.csc(d / "game" / "GameVirt.dll", d / "GameVirt.cs",
                 f"-r:{d / 'ext' / 'MissingRoot.dll'}", f"-r:{d / 'game' / 'LibVirt.dll'}")
        r = subprocess.run([str(self.exe), "bind", str(d / "game" / "GameVirt.dll"), "LibVirt", str(d / "repl")],
                           capture_output=True, text=True, timeout=60)
        self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
        self.assertNotIn("Unhandled Exception", r.stderr)
        self.assertIn("UNRESOLVED override System.Void G.Child::Extra()", r.stdout)
        self.assertIn("MissingRoot", r.stdout)

        # Case 2: Derives needs missing base assembly to check protected field access.
        d2 = self.dir / "missing-needed-prot"
        (d2 / "ext").mkdir(parents=True)
        (d2 / "game").mkdir(parents=True)
        (d2 / "ext" / "MissingProtBase.cs").write_text(
            "namespace Ext { public class ProtBase {} }\n", encoding="utf-8")
        (d2 / "GameProt.cs").write_text(
            "namespace G {\n"
            "  public class Reader : Ext.ProtBase {\n"
            "    public float Read(L.Control c) { return c.lowerDeadZone; }\n"
            "  }\n"
            "}\n", encoding="utf-8")
        self.csc(d2 / "ext" / "MissingProtBase.dll", d2 / "ext" / "MissingProtBase.cs")
        self.csc(d2 / "game" / "GameProt.dll", d2 / "GameProt.cs",
                 f"-r:{d2 / 'ext' / 'MissingProtBase.dll'}", f"-r:{self.dir / 'game' / 'Lib.dll'}")
        r2 = subprocess.run([str(self.exe), "bind", str(d2 / "game" / "GameProt.dll"), "Lib",
                             str(self.dir / "PROTECTEDFIELD")],
                            capture_output=True, text=True, timeout=60)
        self.assertEqual(r2.returncode, 1, r2.stdout + r2.stderr)
        self.assertNotIn("Unhandled Exception", r2.stderr)
        self.assertIn("UNRESOLVED field System.Single L.Control::lowerDeadZone", r2.stdout)
        self.assertIn("MissingProtBase", r2.stdout)

    def test_fallback_search_dir_catches_intermediate_interface_break(self):
        """Lib/Mid/Game with L.IT::B(): when an intermediate assembly (Mid) lives in a fallback search folder
        (such as rewind/assemblies or Unity's managed dirs) rather than Game's folder, --search resolves Mid and
        catches concrete Game types that fail to implement a new abstract method on L.IT — while still pinning
        Lib to the replacement folder even if an older Lib.dll also sits in the fallback folder."""
        d = self.dir / "fallback-mid"
        for sub in ("orig", "mid", "game", "repl"):
            (d / sub).mkdir(parents=True)
        (d / "Lib.cs").write_text(
            "namespace L {\n"
            "  public interface IT {\n"
            "    void A();\n"
            "#if BREAK\n"
            "    void B();\n"
            "#endif\n"
            "  }\n"
            "}\n", encoding="utf-8")
        (d / "Mid.cs").write_text(
            "namespace M {\n"
            "  public abstract class MidBase : L.IT { public void A() {} }\n"
            "  public interface IMid : L.IT {}\n"
            "}\n", encoding="utf-8")
        (d / "Game.cs").write_text(
            "namespace G {\n"
            "  public class ImplBase : M.MidBase {}\n"
            "  public class ImplIface : M.IMid { public void A() {} }\n"
            "}\n", encoding="utf-8")
        self.csc(d / "orig" / "Lib.dll", d / "Lib.cs")
        self.csc(d / "repl" / "Lib.dll", d / "Lib.cs", "-define:BREAK")
        self.csc(d / "mid" / "Mid.dll", d / "Mid.cs", f"-r:{d / 'orig' / 'Lib.dll'}")
        # Plant the original Lib.dll inside mid/ (like rewind/assemblies holds the original replaced DLL):
        # PinnedResolver must still bind Lib to repl/Lib.dll, never mid/Lib.dll.
        shutil.copy2(d / "orig" / "Lib.dll", d / "mid" / "Lib.dll")
        self.csc(d / "game" / "Game.dll", d / "Game.cs",
                 f"-r:{d / 'orig' / 'Lib.dll'}", f"-r:{d / 'mid' / 'Mid.dll'}")

        # With --search mid against repl/Lib.dll: catches BOTH missing L.IT::B implementations.
        r = subprocess.run([str(self.exe), "bind", str(d / "game" / "Game.dll"), "Lib", str(d / "repl"),
                            "--search", str(d / "mid")], capture_output=True, text=True, timeout=60)
        self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
        self.assertIn("UNRESOLVED interface L.IT::B not implemented by G.ImplBase", r.stdout)
        self.assertIn("UNRESOLVED interface L.IT::B not implemented by G.ImplIface", r.stdout)

        # With --search mid against orig/Lib.dll (no B()): binds cleanly.
        r_ok = subprocess.run([str(self.exe), "bind", str(d / "game" / "Game.dll"), "Lib", str(d / "orig"),
                               "--search", str(d / "mid")], capture_output=True, text=True, timeout=60)
        self.assertEqual(r_ok.returncode, 0, r_ok.stdout + r_ok.stderr)
        self.assertIn("0 unresolved", r_ok.stdout)

    def test_search_order_unity_before_rewind_avoids_false_rejection(self):
        """Should-fix 6: searching Unity's engine/BCL directories before Rewind fallbacks prevents a stripped/older
        Rewind Mid.dll from shadowing the Unity Mid.dll that UnityLinker links against and causing a false rejection."""
        d = self.dir / "search-order-mid"
        for sub in ("orig", "repl", "unity_engine", "rewind_asm", "game"):
            (d / sub).mkdir(parents=True)
        (d / "Lib.cs").write_text(
            "namespace L {\n"
            "  public interface IT {\n"
            "    void A();\n"
            "    void B();\n"
            "  }\n"
            "}\n", encoding="utf-8")
        # Unity's real Mid.dll implements BOTH A() and B().
        (d / "MidUnity.cs").write_text(
            "namespace M {\n"
            "  public abstract class MidBase : L.IT {\n"
            "    public void A() {}\n"
            "    public void B() {}\n"
            "  }\n"
            "}\n", encoding="utf-8")
        # Rewind's recovered Mid.dll is missing B() (stripped/incomplete stub).
        (d / "MidRewind.cs").write_text(
            "namespace M {\n"
            "  public abstract class MidBase : L.IT {\n"
            "    public void A() {}\n"
            "  }\n"
            "}\n", encoding="utf-8")
        (d / "Game.cs").write_text(
            "namespace G {\n"
            "  public class Impl : M.MidBase {}\n"
            "}\n", encoding="utf-8")
        self.csc(d / "orig" / "Lib.dll", d / "Lib.cs")
        self.csc(d / "repl" / "Lib.dll", d / "Lib.cs")
        self.csc(d / "unity_engine" / "Mid.dll", d / "MidUnity.cs", f"-r:{d / 'orig' / 'Lib.dll'}")
        # Compile Rewind's stripped Mid against a Lib (same assembly name "Lib") without B() so csc accepts it.
        (d / "LibNoB.cs").write_text("namespace L { public interface IT { void A(); } }\n", encoding="utf-8")
        self.csc(d / "rewind_asm" / "Lib.dll", d / "LibNoB.cs")
        self.csc(d / "rewind_asm" / "Mid.dll", d / "MidRewind.cs", f"-r:{d / 'rewind_asm' / 'Lib.dll'}")
        self.csc(d / "game" / "Game.dll", d / "Game.cs",
                 f"-r:{d / 'orig' / 'Lib.dll'}", f"-r:{d / 'unity_engine' / 'Mid.dll'}")

        # Searching Unity engine BEFORE Rewind resolves Unity's Mid.dll -> binds cleanly.
        r_good = subprocess.run([str(self.exe), "bind", str(d / "game" / "Game.dll"), "Lib", str(d / "repl"),
                                 "--search", str(d / "unity_engine"), "--search", str(d / "rewind_asm")],
                                capture_output=True, text=True, timeout=60)
        self.assertEqual(r_good.returncode, 0, r_good.stdout + r_good.stderr)
        self.assertIn("0 unresolved", r_good.stdout)

        # Confirm the old reversed order (Rewind before Unity) reproduces the false rejection.
        r_bad = subprocess.run([str(self.exe), "bind", str(d / "game" / "Game.dll"), "Lib", str(d / "repl"),
                                "--search", str(d / "rewind_asm"), "--search", str(d / "unity_engine")],
                               capture_output=True, text=True, timeout=60)
        self.assertEqual(r_bad.returncode, 1, r_bad.stdout + r_bad.stderr)
        self.assertIn("UNRESOLVED interface L.IT::B not implemented by G.Impl", r_bad.stdout)

    def test_pinned_resolver_caches_fallback_assemblies(self):
        """Should-fix 7: PinnedResolver caches fallback assemblies by full name so each fallback DLL is read once."""
        cecil = BIN / "Mono.Cecil.dll"
        if not cecil.is_file():
            self.skipTest("no Mono.Cecil.dll next to RecoveredRepairs.exe")
        d = self.dir / "resolver-cache"
        for sub in ("repl", "mid", "probe"):
            (d / sub).mkdir(parents=True)
        (d / "Lib.cs").write_text("namespace L { public class C {} }\n", encoding="utf-8")
        (d / "Mid.cs").write_text("namespace M { public class Helper {} }\n", encoding="utf-8")
        self.csc(d / "repl" / "Lib.dll", d / "Lib.cs")
        self.csc(d / "mid" / "Mid.dll", d / "Mid.cs")
        (d / "probe" / "Probe.cs").write_text(
            "using System;\n"
            "using System.IO;\n"
            "using System.Reflection;\n"
            "using Mono.Cecil;\n"
            "static class Probe {\n"
            "  static int Main(string[] args) {\n"
            "    Assembly drv = Assembly.LoadFrom(args[0]);\n"
            "    Type prType = drv.GetType(\"Bind+PinnedResolver\", true);\n"
            "    var resolver = (DefaultAssemblyResolver)Activator.CreateInstance(prType, new object[] { \"Lib\", args[1] });\n"
            "    resolver.AddSearchDirectory(args[2]);\n"
            "    var midRef = new AssemblyNameReference(\"Mid\", new Version(0, 0, 0, 0));\n"
            "    AssemblyDefinition a1 = resolver.Resolve(midRef);\n"
            "    // Delete Mid.dll from disk: subsequent lookups must hit the in-memory cache.\n"
            "    File.Delete(Path.Combine(args[2], \"Mid.dll\"));\n"
            "    AssemblyDefinition a2 = resolver.Resolve(midRef);\n"
            "    AssemblyDefinition a3 = resolver.Resolve(midRef, new ReaderParameters());\n"
            "    if (!Object.ReferenceEquals(a1, a2) || !Object.ReferenceEquals(a1, a3)) {\n"
            "      Console.Error.WriteLine(\"cache miss: distinct AssemblyDefinition instances returned\");\n"
            "      return 1;\n"
            "    }\n"
            "    Console.WriteLine(\"CACHE_HIT_OK\");\n"
            "    return 0;\n"
            "  }\n"
            "}\n", encoding="utf-8")
        probe_exe = d / "probe" / "Probe.exe"
        shutil.copy2(cecil, d / "probe" / "Mono.Cecil.dll")
        r_csc = subprocess.run([str(CSC), "-nologo", "-target:exe", f"-out:{probe_exe}",
                                f"-r:{cecil}", str(d / "probe" / "Probe.cs")],
                               capture_output=True, text=True)
        self.assertEqual(r_csc.returncode, 0, r_csc.stdout + r_csc.stderr)
        r = subprocess.run([str(probe_exe), str(self.exe), str(d / "repl" / "Lib.dll"), str(d / "mid")],
                           capture_output=True, text=True, timeout=30)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("CACHE_HIT_OK", r.stdout)


if __name__ == "__main__":
    unittest.main()

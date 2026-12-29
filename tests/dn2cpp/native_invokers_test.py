"""ctest native_invokers: what a dn2cpp build gives the methods and fields Radical reaches by reflection.

Radical calls these through il2cpp_runtime_invoke:
- MonoBehaviour messages (Awake, Update, OnEnable, the uGUI hierarchy messages);
- the UnityEngine methods it looks up by name (tools/dn2cpp-radical/EngineCalledMethods.cs): Tilemap's hooks, which
  runtime/bindings/tilemap.cpp calls as Unity's native side does (TileBase.GetTileDataNoRef, GetTileAnimationDataNoRef or
  the by-ref GetTileAnimationDataRef, ITilemap.SetTilemapInstance), the scene events, AsyncOperation's completion;
- what a port's --preserve-list names.
It also reads TileData's and TileAnimationData's fields by name.

A method-table row without an invoker makes il2cpp_runtime_invoke raise an ExecutionEngineException
(runtime/dn2cpp/dn2cpp_radical.cpp), and a missing row makes the engine's lookup fail. A field row without an offset
reads garbage. The test tells these states apart: "ok", "absent" (no row) and "null invoker" (a row with no invoker; for
a field, no offset).

The fixture is a stub UnityEngine.CoreModule, a stub UnityEngine.TilemapModule, a game and a script library.
The library isn't a root assembly, so only message discovery keeps its private callbacks. The Tilemap stub
has the members and attributes of Unity 6000.3's Modules/Tilemap/Managed/TileBase.cs and ITilemap.cs: GetTileDataNoRef,
GetTileAnimationDataNoRef and SetTilemapInstance are not [RequiredByNativeCode]; GetTileAnimationDataRef,
ITilemap.CreateInstance and the class-level attributes are. A pipeline that only roots annotated members therefore
fails here as it would on Unity's real assemblies.

Refs.il also holds a shape of recovered IL that csc can't write: a castclass to an internal CoreLib type
(System.OrdinalCaseSensitiveComparer) through an unsigned mscorlib reference, as Rewind writes them. The transpile must
check it against that type: dn2cpp refuses a cast whose target it can't resolve, which stopped T2D's Vita build.

It also pins what is *not* kept, so builds don't grow: a [RequiredByNativeCode] method of an engine class no game class
extends (Camera.FireOnPreCull here) stays unrooted, and a member only a preserve list names is kept only with the list.

The fixture is compiled with the .NET Framework's csc. It is transpiled with tools/dn2cpp-radical as
tools/recovered/build.py does (--auto-ref --no-ildiet --root-assembly Game), with --trim-reflection off and on, each
without and with a port's --preserve-list. Only the generated C++ is read.

The dn2cpp checkout must pass build.py's pin check (vita.dn2cpp_source: the pinned base with the patch applied, or
RADICAL_DN2CPP_UNPINNED=1) before anything is built or reused. The transpiler CLI is built once per validated source
fingerprint (the checkout's tree, the patch, the backend's sources and the dotnet executable) into
<work>/dn2cpp-cli/<fingerprint>. Each run transpiles into a fresh child of --work and deletes only that child.

Every member is expected "ok" unless STATES says otherwise. KNOWN_GAPS lists members that should be "ok" but aren't
yet, with the state they fail in: XFAIL while they do, FAIL if they fail another way, XPASS (a failure) once they pass,
so the list stays true.

Exit 77 (ctest SKIP_RETURN_CODE) when there is no csc, no dn2cpp checkout at all, or no .NET 11 dotnet. A dn2cpp
checkout that is given or found but isn't the pinned one fails.

    python -I tests/dn2cpp/native_invokers_test.py [--work DIR] [--keep]
"""
import argparse
import hashlib
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "recovered"))
import build  # noqa: E402
import vita  # noqa: E402

SKIP = 77
CSC_TIMEOUT = 120
DOTNET_BUILD_TIMEOUT = 1200
TRANSPILE_TIMEOUT = 600

CORE_CS = r"""
using System;
namespace UnityEngine.Scripting {
    [AttributeUsage(AttributeTargets.All, Inherited = false)]
    public sealed class RequiredByNativeCodeAttribute : Attribute {}
}
namespace UnityEngine {
    public class Object {}
    public class Component : Object {}
    public class Behaviour : Component {}
    public class MonoBehaviour : Behaviour {
        // Unity's own: the engine calls it as a script is destroyed, to cancel destroyCancellationToken's source.
        [Scripting.RequiredByNativeCode]
        private void RaiseCancellation() {}
    }
    public class ScriptableObject : Object {}
    public sealed class GameObject : Object {}
    public sealed class Sprite : Object {}
    public interface ISerializationCallbackReceiver { void OnBeforeSerialize(); void OnAfterDeserialize(); }
    // Engine classes no game class extends. Radical calls InvokeCompletionEvent by name (EngineCalledMethods);
    // FireOnPreCull is only [RequiredByNativeCode]: Radical never calls it, so it must not be rooted.
    public class AsyncOperation {
        internal System.IntPtr m_Ptr;
        bool m_Done;
        public event System.Action<AsyncOperation> completed;
        [Scripting.RequiredByNativeCode]
        internal void InvokeCompletionEvent() { if (completed != null) completed(this); }
        public bool isDone { get { return m_Done; } }
    }
    // Sealed, made by the engine for an event receiver (Radical runs its constructor by name).
    public sealed class AnimationEvent {
        internal float m_Time;
        internal string m_FunctionName;
        public AnimationEvent() { m_Time = 0f; m_FunctionName = ""; }
    }
    public sealed class Camera : Behaviour {
        public static int Culls;
        [Scripting.RequiredByNativeCode]
        private static void FireOnPreCull(Camera cam) { Culls += 1; }
    }
    public struct Vector3Int { public int m_X, m_Y, m_Z; }
    public struct Color { public float r, g, b, a; }
    public struct Matrix4x4 { public float m00, m10, m20, m30, m01, m11, m21, m31, m02, m12, m22, m32, m03, m13, m23, m33; }
}
namespace UnityEngine.Events {
    // Unity's deserializer calls an engine class's ISerializationCallbackReceiver too (explicit, as UnityEventBase's).
    public abstract class UnityEventBase : ISerializationCallbackReceiver {
        int m_Dirty;
        void ISerializationCallbackReceiver.OnBeforeSerialize() { m_Dirty = 0; }
        void ISerializationCallbackReceiver.OnAfterDeserialize() { m_Dirty = 1; }
    }
    public class UnityEvent : UnityEventBase {}
}
namespace UnityEngine.SceneManagement {
    public struct Scene { public int m_Handle; }
    public class SceneManager {
        public static event System.Action<Scene, int> sceneLoaded;
        [Scripting.RequiredByNativeCode]
        private static void Internal_SceneLoaded(Scene scene, int mode) { if (sceneLoaded != null) sceneLoaded(scene, mode); }
    }
}
"""

# Unity 6000.3's TileBase.cs and ITilemap.cs, the members Radical or Unity's native side call, attributes as published.
TILEMAP_CS = r"""
using UnityEngine.Scripting;
namespace UnityEngine.Tilemaps {
    public enum TileFlags { None = 0 }
    public struct TileData {
        Sprite m_Sprite; Color m_Color; Matrix4x4 m_Transform; GameObject m_GameObject; TileFlags m_Flags; int m_ColliderType;
        public Sprite sprite { get { return m_Sprite; } set { m_Sprite = value; } }
    }
    public struct TileAnimationData {
        Sprite[] m_AnimatedSprites; float m_AnimationSpeed; float m_AnimationStartTime; int m_Flags;
        public Sprite[] animatedSprites { get { return m_AnimatedSprites; } set { m_AnimatedSprites = value; } }
    }
    public sealed class Tilemap : Behaviour {}
    [RequiredByNativeCode]
    public class ITilemap {
        internal static ITilemap s_Instance;
        internal Tilemap m_Tilemap;
        internal ITilemap() {}
        public ITilemap(Tilemap tilemap) { m_Tilemap = tilemap; }
        internal void SetTilemapInstance(Tilemap tilemap) { m_Tilemap = tilemap; }
        public virtual Sprite GetSprite(Vector3Int position) { return null; }
        [RequiredByNativeCode]
        private static ITilemap CreateInstance() { s_Instance = new ITilemap(); return s_Instance; }
    }
    [RequiredByNativeCode]
    public abstract class TileBase : ScriptableObject {
        [RequiredByNativeCode]
        public virtual void RefreshTile(Vector3Int position, ITilemap tilemap) {}
        [RequiredByNativeCode]
        public virtual void GetTileData(Vector3Int position, ITilemap tilemap, ref TileData tileData) {}
        private TileData GetTileDataNoRef(Vector3Int position, ITilemap tilemap) {
            TileData tileData = default(TileData);
            GetTileData(position, tilemap, ref tileData);
            return tileData;
        }
        [RequiredByNativeCode]
        public virtual bool GetTileAnimationData(Vector3Int position, ITilemap tilemap, ref TileAnimationData tileAnimationData) { return false; }
        private TileAnimationData GetTileAnimationDataNoRef(Vector3Int position, ITilemap tilemap) {
            TileAnimationData tileAnimationData = default(TileAnimationData);
            GetTileAnimationData(position, tilemap, ref tileAnimationData);
            return tileAnimationData;
        }
        [RequiredByNativeCode]
        private void GetTileAnimationDataRef(Vector3Int position, ITilemap tilemap, ref TileAnimationData tileAnimationData, ref bool hasAnimation) {
            hasAnimation = GetTileAnimationData(position, tilemap, ref tileAnimationData);
        }
        [RequiredByNativeCode]
        public virtual bool StartUp(Vector3Int position, ITilemap tilemap, GameObject go) { return false; }
    }
}
"""

# A ref return (C# 7, beyond the .NET Framework's csc): no invoker, since it would hand back a raw address where IL2CPP
# boxes the value. Assembled with the Framework's ilasm and rooted as its own assembly.
REFS_IL = r"""
.assembly extern mscorlib {}
.assembly Refs {}
.module Refs.dll
.class public abstract sealed auto ansi beforefieldinit Game.Refs extends [mscorlib]System.Object {
  .method public hidebysig static int32& Pick(int32& v) cil managed { .maxstack 1 ldarg.0 ret }
  .method public hidebysig static int32 Plain(int32& v) cil managed { .maxstack 1 ldarg.0 ldind.i4 ret }
  // Recovered IL (Rewind, from an IL2CPP game) names mscorlib's internal types: Unity's mscorlib is the corlib.
  .method public hidebysig static object Comparer() cil managed {
    .maxstack 1
    call class [mscorlib]System.StringComparer [mscorlib]System.StringComparer::get_Ordinal()
    castclass [mscorlib]System.OrdinalCaseSensitiveComparer
    ret
  }
}
"""

GAME_CS = r"""
using UnityEngine;
using UnityEngine.Tilemaps;
namespace Game {
    public class GrassTile : TileBase {
        public Sprite grass;
        public Sprite[] frames;
        public override void GetTileData(Vector3Int position, ITilemap tilemap, ref TileData tileData) { tileData.sprite = grass; }
        public override bool GetTileAnimationData(Vector3Int position, ITilemap tilemap, ref TileAnimationData data) {
            data.animatedSprites = frames;
            return frames != null;
        }
    }
    public static class Versions {
        public static string Text() { return new System.Version(1, 2).ToString(); }
    }
}
"""

SCRIPTS_CS = r"""
using UnityEngine;
namespace Game {
    public class Mover : MonoBehaviour {
        public UnityEngine.Events.UnityEvent onHit;  // a serialized engine UnityEvent
        public static int Hits;
        void Awake() { Hits += 1; }
        void OnEnable() { Hits += 2; }
        void Start() { Hits += 4; }
        void Update() { Hits += 8; }
        void OnTransformParentChanged() { Hits += 16; }
        void OnCanvasGroupChanged() { Hits += 32; }
        void OnRectTransformDimensionsChange() { Hits += 64; }
        void OnDisable() { Hits += 128; }
        void OnDestroy() { Hits += 256; }
        void OnLevelWasLoaded(int level) { Hits += level; }
    }
    public class Listener : MonoBehaviour {
        void OnLevelWasLoaded() { Mover.Hits++; }
    }
}
"""

# Methods the engine invokes by reflection, or a port preserves: (class type-info name, method).
HOOKS = [
    ("ti_Game_Mover", "Awake"),
    ("ti_Game_Mover", "OnEnable"),
    ("ti_Game_Mover", "Start"),
    ("ti_Game_Mover", "Update"),
    ("ti_Game_Mover", "OnTransformParentChanged"),
    ("ti_Game_Mover", "OnCanvasGroupChanged"),
    ("ti_Game_Mover", "OnRectTransformDimensionsChange"),
    ("ti_Game_Mover", "OnDisable"),
    ("ti_Game_Mover", "OnDestroy"),
    ("ti_Game_Mover", "OnLevelWasLoaded"),
    ("ti_Game_Listener", "OnLevelWasLoaded"),
    ("ti_UnityEngine_Tilemaps_TileBase", "GetTileDataNoRef"),
    ("ti_UnityEngine_Tilemaps_TileBase", "GetTileAnimationDataNoRef"),
    ("ti_UnityEngine_Tilemaps_TileBase", "GetTileAnimationDataRef"),
    ("ti_UnityEngine_Tilemaps_TileBase", "StartUp"),
    ("ti_UnityEngine_Tilemaps_ITilemap", "SetTilemapInstance"),
    ("ti_UnityEngine_Tilemaps_ITilemap", "GetSprite"),
    ("ti_UnityEngine_SceneManagement_SceneManager", "Internal_SceneLoaded"),
    ("ti_UnityEngine_AsyncOperation", "InvokeCompletionEvent"),
    ("ti_UnityEngine_MonoBehaviour", "RaiseCancellation"),
    ("ti_UnityEngine_Camera", "FireOnPreCull"),
    ("ti_UnityEngine_Events_UnityEventBase", "UnityEngine.ISerializationCallbackReceiver.OnBeforeSerialize"),
    ("ti_UnityEngine_Events_UnityEventBase", "UnityEngine.ISerializationCallbackReceiver.OnAfterDeserialize"),
    ("ti_UnityEngine_AsyncOperation", "get_isDone"),
    ("ti_UnityEngine_AnimationEvent", ".ctor"),
    ("ti_Game_Refs", "Pick"),
    ("ti_Game_Refs", "Plain"),
    ("ti_System_Version", "get_Major"),
]
# Fields runtime/bindings/tilemap.cpp reads by name (il2cpp_field_get_value needs a real offset).
FIELDS = [("ti_UnityEngine_Tilemaps_TileData", f) for f in ("m_Sprite", "m_Color", "m_Transform", "m_Flags")] + [
    ("ti_UnityEngine_Tilemaps_TileAnimationData", f)
    for f in ("m_AnimatedSprites", "m_AnimationSpeed", "m_AnimationStartTime", "m_Flags")]

# A port's --preserve-list: members only it keeps (Radical never calls ITilemap.GetSprite or Version.Major by name),
# one of them in the BCL.
PRESERVE = """UnityEngine.Tilemaps.ITilemap::GetSprite
System.Version::get_Major
"""

# The transpiles: (name, --trim-reflection, --preserve-list).
NO_TRIM, TRIM, NO_TRIM_PL, TRIM_PL = "no trim", "--trim-reflection", "no trim, preserve list", "--trim-reflection, preserve list"
MODES = [(NO_TRIM, False, False), (TRIM, True, False), (NO_TRIM_PL, False, True), (TRIM_PL, True, True)]

OK, ABSENT, NULL = "ok", "absent", "null invoker"
ITM, CAM = "ti_UnityEngine_Tilemaps_ITilemap", "ti_UnityEngine_Camera"

# Where the right answer isn't "ok", by (mode, class, member):
# - nothing keeps a method no IL calls and nobody names: untrimmed, its row is listed without a body ("null invoker",
#   and il2cpp_runtime_invoke raises for it); trimmed, an engine class's row goes ("absent");
# - Camera.FireOnPreCull is [RequiredByNativeCode] on an engine class no game class extends, and Radical never calls
#   it: rooting it (and every such method in every module) would only grow the build;
# - ITilemap.GetSprite and System.Version.get_Major are kept only by the port's preserve list, in both trims (a BCL
#   class appears in the tables only for what a rule names);
# - a ref return gets no invoker anywhere: a row without one untrimmed, none trimmed (a game method without an
#   invokable body isn't listed then).
VER, REFS = "ti_System_Version", "ti_Game_Refs"
STATES = {
    (NO_TRIM, CAM, "FireOnPreCull"): NULL, (NO_TRIM_PL, CAM, "FireOnPreCull"): NULL,
    (TRIM, CAM, "FireOnPreCull"): ABSENT, (TRIM_PL, CAM, "FireOnPreCull"): ABSENT,
    (NO_TRIM, ITM, "GetSprite"): NULL, (TRIM, ITM, "GetSprite"): ABSENT,
    (NO_TRIM, VER, "get_Major"): ABSENT, (TRIM, VER, "get_Major"): ABSENT,
    (NO_TRIM, REFS, "Pick"): NULL, (NO_TRIM_PL, REFS, "Pick"): NULL,
    (TRIM, REFS, "Pick"): ABSENT, (TRIM_PL, REFS, "Pick"): ABSENT,
}

# Members that should be "ok" but aren't yet: (mode, class, member) -> the state they fail in, with the reason.
KNOWN_GAPS = {}


class Fail(Exception):
    pass


def clean_env():
    return {k: v for k, v in os.environ.items() if k.lower() not in ("http_proxy", "https_proxy", "all_proxy")}


def framework_ilasm():
    """The .NET Framework 4 ilasm.exe under the Windows directory, or None."""
    windir = os.environ.get("WINDIR") or os.environ.get("SystemRoot")
    if not windir:
        return None
    exe = Path(windir) / "Microsoft.NET" / "Framework64" / "v4.0.30319" / "ilasm.exe"
    return exe if exe.is_file() else None


def framework_csc():
    """The .NET Framework 4 csc.exe under the Windows directory, or None."""
    windir = os.environ.get("WINDIR") or os.environ.get("SystemRoot")
    if not windir:
        return None
    exe = Path(windir) / "Microsoft.NET" / "Framework64" / "v4.0.30319" / "csc.exe"
    return exe if exe.is_file() else None


def run(cmd, what, timeout, **kw):
    try:
        r = subprocess.run([str(c) for c in cmd], capture_output=True, text=True, timeout=timeout, **kw)
    except subprocess.TimeoutExpired:
        raise Fail(f"{what} took over {timeout} s")
    if r.returncode != 0:
        raise Fail(f"{what} exited {r.returncode}\n{r.stdout[-4000:]}{r.stderr[-2000:]}")
    return r


def source_fingerprint(source, dotnet, proj):
    """The validated dn2cpp source (vita.dn2cpp_source), the backend's own sources and the dotnet that builds them."""
    h = hashlib.sha256()
    for k in ("base", "patch", "tree", "pinned"):
        h.update(f"{k}\0{source[k]}\n".encode())
    h.update(f"dotnet\0{Path(dotnet).resolve()}\n".encode())
    for f in sorted(proj.parent.iterdir()):
        if f.is_file() and f.suffix in (".cs", ".csproj", ".props", ".targets"):
            h.update(f"{f.name}\0".encode() + hashlib.sha256(f.read_bytes()).hexdigest().encode() + b"\n")
    return h.hexdigest()[:24]


def cached_cli(cache_root, fingerprint, dotnet, dn2cpp, proj):
    """dn2cpp.dll built from exactly this fingerprint's sources: a copy of the backend project built into
    <cache_root>/<fingerprint>, made under a temporary name and renamed into place when done."""
    final = cache_root / fingerprint
    cli = final / "bin" / "dn2cpp.dll"
    if cli.is_file():
        return cli
    cache_root.mkdir(parents=True, exist_ok=True)
    staging = Path(tempfile.mkdtemp(prefix=f"{fingerprint}-", dir=cache_root))
    try:
        src = staging / "src"
        src.mkdir()
        for f in proj.parent.iterdir():
            if f.is_file() and f.suffix in (".cs", ".csproj", ".props", ".targets"):
                shutil.copy2(f, src / f.name)
        print(f"> dotnet build {proj.name} (source {fingerprint})", flush=True)
        run([dotnet, "build", src / proj.name, "-c", "Release", f"-p:Dn2CppRoot={dn2cpp}", f"-p:OutDir={staging / 'bin'}/",
             "-m:2", "-nodeReuse:false", "-p:UseSharedCompilation=false"],
            "dotnet build of tools/dn2cpp-radical", DOTNET_BUILD_TIMEOUT, env=clean_env())
        if not (staging / "bin" / "dn2cpp.dll").is_file():
            raise Fail("dotnet build of tools/dn2cpp-radical made no dn2cpp.dll")
        try:
            staging.rename(final)
        except OSError:
            if not cli.is_file():  # another run won the rename: use its build
                raise
    finally:
        if staging.exists():
            shutil.rmtree(staging, ignore_errors=True)
    return cli


def _class_cid(gen, ti):
    m = re.search(r"RadicalClassDesc _rad_cls_([0-9a-f]+(?:_\d+)?) = \{\s*&" + re.escape(ti) + r",", gen)
    return m.group(1) if m else None


def _table_body(gen, prefix, cid):
    m = re.search(r"static const \w+ " + prefix + re.escape(cid) + r"\[\] = \{(.*?)\n\};", gen, re.S)
    return m.group(1) if m else ""


def method_rows(gen, ti, method):
    cid = _class_cid(gen, ti)
    if not cid:
        return []
    pat = re.compile(r'^\s*\{ "' + re.escape(method) + r'",')
    return [ln for ln in _table_body(gen, "_rad_methods_", cid).splitlines() if pat.match(ln)]


def method_state(gen, ti, method):
    rows = method_rows(gen, ti, method)
    if not rows:
        return ABSENT
    return OK if all("reinterpret_cast<void*>(&" in ln for ln in rows) else NULL


def field_state(gen, ti, field):
    cid = _class_cid(gen, ti)
    if not cid:
        return ABSENT
    pat = re.compile(r'^\s*\{ "' + re.escape(field) + r'", &\w+,')
    rows = [ln for ln in _table_body(gen, "_rad_fields_", cid).splitlines() if pat.match(ln)]
    if not rows:
        return ABSENT
    return NULL if any("kRadicalInvalidFieldOffset" in ln for ln in rows) else OK


def has_definition(text, name_re):
    """A function definition (a parameter list followed by a body), not just its forward declaration."""
    return re.search(name_re + r"\([^;{)]*\)\s*\{", text) is not None


def check(mode, ti, member, state, kind):
    """One PASS/XFAIL/XPASS/FAIL line; returns the failures it adds."""
    key = (mode, ti, member)
    what = f"[{mode}] {ti[3:]}.{member}"
    gap = KNOWN_GAPS.get(key)
    if gap is not None:
        if state == gap:
            print(f"XFAIL: {what} has {kind} (known gap: {state})")
            return 0
        if state == OK:
            print(f"XPASS: {what} has {kind}: the gap is closed, remove it from KNOWN_GAPS")
        else:
            print(f"FAIL: {what}: expected the known gap '{gap}', got '{state}'")
        return 1
    want = STATES.get(key, OK)
    ok = state == want
    expectation = f"has {kind}" if want == OK else f"is '{want}'"
    print(f"{'PASS' if ok else 'FAIL'}: {what} {expectation}{'' if ok else f' (got {state})'}")
    return 0 if ok else 1


def transpile_and_check(p, cli, fw_dir, run_dir, dlls):
    core, tilemap, game, scripts, refs = dlls
    failures = 0
    (run_dir / "preserve.txt").write_text(PRESERVE, encoding="utf-8")
    for mode, trim, preserve in MODES:
        out = run_dir / ("cpp-" + re.sub(r"[^a-z]+", "-", mode).strip("-"))
        out.mkdir()
        cmd = [p.dotnet, "--fx-version", fw_dir.name, cli, game, "-o", out, "--auto-ref", "--no-ildiet",
               "-r", core, "-r", tilemap, "-r", scripts, "-r", refs, "--root-assembly", "Game", "--root-assembly", "Refs"]
        if trim:
            cmd.append("--trim-reflection")
        if preserve:
            cmd += ["--preserve-list", run_dir / "preserve.txt"]
        run(cmd, f"dn2cpp ({mode})", TRANSPILE_TIMEOUT, env=clean_env())
        gen = "\n".join(f.read_text(encoding="utf-8", errors="ignore") for f in sorted(out.glob("generated*.cpp")))
        header = (out / "generated.h").read_text(encoding="utf-8", errors="ignore") if (out / "generated.h").is_file() else ""
        for ti, method in HOOKS:
            failures += check(mode, ti, method, method_state(gen, ti, method), "an invoker")
        for ti, field in FIELDS:
            failures += check(mode, ti, field, field_state(gen, ti, field), "an offset")
        # il2cpp_runtime_invoke raises a System.ExecutionEngineException for a method without an invoker: its type
        # info reaches the bridge in the module registration.
        reg = re.search(r"_rad_module_reg = \{[^;]*\};", gen)
        ok = bool(reg) and reg.group(0).rstrip(" };").endswith("&ti_System_ExecutionEngineException")
        print(f"{'PASS' if ok else 'FAIL'}: [{mode}] the module registration names System.ExecutionEngineException")
        failures += 0 if ok else 1
        # The game tile's overrides are what the hooks dispatch to (the engine never invokes them by name): their
        # bodies are defined, for the vtable.
        for method in ("GetTileData", "GetTileAnimationData"):
            ok = has_definition(gen + "\n" + header, r"\bGrassTile_" + method + r"_m\d+")
            print(f"{'PASS' if ok else 'FAIL'}: [{mode}] Game.GrassTile.{method} is defined")
            failures += 0 if ok else 1
        # A castclass to a CoreLib type the mscorlib facade doesn't forward (internal) checks against that type.
        ok = bool(re.search(r"dn2cpp_castclass(?:_sealed|_class)?\([^;]*&ti_System_OrdinalCaseSensitiveComparer\)", gen + "\n" + header))
        print(f"{'PASS' if ok else 'FAIL'}: [{mode}] castclass [mscorlib]System.OrdinalCaseSensitiveComparer has its type")
        failures += 0 if ok else 1
        # Zero-arg void instance methods on reference types store their body pointer directly (direct_void0=1)
        # rather than emitting a _rad_inv_ thunk.
        for ti, method in (("ti_UnityEngine_MonoBehaviour", "RaiseCancellation"), ("ti_UnityEngine_AsyncOperation", "InvokeCompletionEvent")):
            rows = method_rows(gen, ti, method)
            ok = bool(rows) and all("reinterpret_cast<void*>(&" in ln and "_rad_inv_" not in ln and ln.rstrip().endswith("1u },") for ln in rows)
            print(f"{'PASS' if ok else 'FAIL'}: [{mode}] {ti[3:]}.{method} uses direct_void0 without thunk")
            failures += 0 if ok else 1
    return failures


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--work", type=Path, default=ROOT / "work" / "tests" / "native-invokers",
                    help="where the CLI cache and each run's own temporary folder go (nothing else is touched)")
    ap.add_argument("--keep", action="store_true", help="keep this run's folder")
    args = ap.parse_args()
    started = time.monotonic()

    csc = framework_csc()
    ilasm = framework_ilasm()
    if not csc or not ilasm:
        print("SKIP: no .NET Framework csc.exe or ilasm.exe under %WINDIR%")
        return SKIP
    a = type("A", (), {"arch": "x64", "config": "Release", "backend": "dn2cpp", "dn2cpp": None, "dotnet": None})()
    p = build.Paths(a, None)
    if not p.dotnet:
        print("SKIP: no .NET 11 dotnet (RADICAL_DOTNET)")
        return SKIP
    if not p.dn2cpp:
        print("SKIP: no dn2cpp checkout (work/dn2cpp, RADICAL_DN2CPP_ROOT)")
        return SKIP

    work = args.work.resolve()
    run_dir = None
    try:
        # build.py's pin check comes first: a missing, unpatched or edited checkout fails here, with how to fix it.
        try:
            source = vita.dn2cpp_source(p.dn2cpp)
        except vita.Failed as e:
            raise Fail(f"{e}")
        fingerprint = source_fingerprint(source, p.dotnet, p.dn2cpp_project)
        cli = cached_cli(work / "dn2cpp-cli", fingerprint, p.dotnet, p.dn2cpp, p.dn2cpp_project)

        work.mkdir(parents=True, exist_ok=True)
        run_dir = Path(tempfile.mkdtemp(prefix="run-", dir=work))
        for name, text in (("UnityEngine.CoreModule.cs", CORE_CS), ("UnityEngine.TilemapModule.cs", TILEMAP_CS),
                           ("Game.cs", GAME_CS), ("Scripts.cs", SCRIPTS_CS)):
            (run_dir / name).write_text(text, encoding="utf-8")
        dlls = []
        for name, refs in (("UnityEngine.CoreModule", []), ("UnityEngine.TilemapModule", ["UnityEngine.CoreModule"]),
                           ("Game", ["UnityEngine.CoreModule", "UnityEngine.TilemapModule"]),
                           ("Scripts", ["UnityEngine.CoreModule"])):
            out = run_dir / f"{name}.dll"
            run([csc, "-nologo", "-target:library", f"-out:{out}", *[f"-r:{run_dir / r}.dll" for r in refs],
                 run_dir / f"{name}.cs"], f"csc {name}.cs", CSC_TIMEOUT)
            dlls.append(out)
        (run_dir / "Refs.il").write_text(REFS_IL, encoding="utf-8")
        run([ilasm, "/nologo", "/quiet", "/dll", f"/output={run_dir / 'Refs.dll'}", run_dir / "Refs.il"], "ilasm Refs.il",
            CSC_TIMEOUT)
        dlls.append(run_dir / "Refs.dll")
        fw_dir = build.dotnet_framework_dir(p.dotnet, target_major=build._dn2cpp_target_major(p.dn2cpp_project))
        failures = transpile_and_check(p, cli, fw_dir, run_dir, dlls)
    except Fail as e:
        print(f"FAIL: {e}")
        return 1
    finally:
        if run_dir and not args.keep:
            shutil.rmtree(run_dir, ignore_errors=True)
    print(f"{'FAILED' if failures else 'ok'} ({failures} failures, {time.monotonic() - started:.1f} s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())

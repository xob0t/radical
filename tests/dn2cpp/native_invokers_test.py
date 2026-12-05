"""ctest native_invokers: what a dn2cpp build gives the methods and fields Radical reaches by reflection.

Radical calls these through il2cpp_runtime_invoke:
- MonoBehaviour messages (Awake, Update, OnEnable, the uGUI hierarchy messages);
- Tilemap's hooks, which runtime/bindings/tilemap.cpp calls as Unity's native side does (TileBase.GetTileDataNoRef,
  GetTileAnimationDataNoRef or the by-ref GetTileAnimationDataRef, ITilemap.SetTilemapInstance).
It also reads TileData's and TileAnimationData's fields by name.

A method-table row without an invoker makes il2cpp_runtime_invoke return null with no exception
(runtime/dn2cpp/dn2cpp_radical.cpp). managed::invoke then reports success and the hook silently does nothing; a
missing row makes the engine's lookup fail. A field row without an offset reads garbage. The test tells these apart.

The fixture is a stub UnityEngine.CoreModule, a stub UnityEngine.TilemapModule and a game assembly. The Tilemap stub
has the members and attributes of Unity 6000.3's Modules/Tilemap/Managed/TileBase.cs and ITilemap.cs: GetTileDataNoRef,
GetTileAnimationDataNoRef and SetTilemapInstance are not [RequiredByNativeCode]; GetTileAnimationDataRef,
ITilemap.CreateInstance and the class-level attributes are. A pipeline fix that only roots annotated members therefore
still leaves the gaps Unity's real assemblies have.

The fixture is compiled with the .NET Framework's csc. It is transpiled with tools/dn2cpp-radical as
tools/recovered/build.py does (--auto-ref --no-ildiet --root-assembly Game), with --trim-reflection off and on, each
without and with a port's --preserve-list. Only the generated C++ is read.

The dn2cpp checkout must pass build.py's pin check (vita.dn2cpp_source: the pinned base with the patch applied, or
RADICAL_DN2CPP_UNPINNED=1) before anything is built or reused. The transpiler CLI is built once per validated source
fingerprint (the checkout's tree, the patch, the backend's sources and the dotnet executable) into
<work>/dn2cpp-cli/<fingerprint>. Each run transpiles into a fresh child of --work and deletes only that child.

Known gaps (EXPECTED) give XFAIL with the reason they fail for: "absent" (no row) or "null invoker" (a row with no
invoker; for fields, no offset). A gap failing for another reason fails the test, and so does one that starts passing
(XPASS), so the list stays true.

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
    public class MonoBehaviour : Behaviour {}
    public class ScriptableObject : Object {}
    public sealed class GameObject : Object {}
    public sealed class Sprite : Object {}
    public struct Vector3Int { public int m_X, m_Y, m_Z; }
    public struct Color { public float r, g, b, a; }
    public struct Matrix4x4 { public float m00, m10, m20, m30, m01, m11, m21, m31, m02, m12, m22, m32, m03, m13, m23, m33; }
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
    public class Mover : MonoBehaviour {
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
    }
}
"""

# Methods the engine invokes by reflection: (class type-info name, method).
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
    ("ti_UnityEngine_Tilemaps_TileBase", "GetTileDataNoRef"),
    ("ti_UnityEngine_Tilemaps_TileBase", "GetTileAnimationDataNoRef"),
    ("ti_UnityEngine_Tilemaps_TileBase", "GetTileAnimationDataRef"),
    ("ti_UnityEngine_Tilemaps_ITilemap", "SetTilemapInstance"),
]
# Fields runtime/bindings/tilemap.cpp reads by name (il2cpp_field_get_value needs a real offset).
FIELDS = [("ti_UnityEngine_Tilemaps_TileData", f) for f in ("m_Sprite", "m_Color", "m_Transform", "m_Flags")] + [
    ("ti_UnityEngine_Tilemaps_TileAnimationData", f)
    for f in ("m_AnimatedSprites", "m_AnimationSpeed", "m_AnimationStartTime", "m_Flags")]

# What a port lists to keep the hooks (build.py --preserve-list), and the fields' structs.
PRESERVE = """UnityEngine.Tilemaps.TileBase::GetTileDataNoRef
UnityEngine.Tilemaps.TileBase::GetTileAnimationDataNoRef
UnityEngine.Tilemaps.TileBase::GetTileAnimationDataRef
UnityEngine.Tilemaps.ITilemap::SetTilemapInstance
"""

# The transpiles: (name, --trim-reflection, --preserve-list).
NO_TRIM, TRIM, NO_TRIM_PL, TRIM_PL = "no trim", "--trim-reflection", "no trim, preserve list", "--trim-reflection, preserve list"
MODES = [(NO_TRIM, False, False), (TRIM, True, False), (NO_TRIM_PL, False, True), (TRIM_PL, True, True)]

OK, ABSENT, NULL = "ok", "absent", "null invoker"
TB, ITM = "ti_UnityEngine_Tilemaps_TileBase", "ti_UnityEngine_Tilemaps_ITilemap"

# Gaps on main, by (mode, class, member) -> why it fails:
# - dn2cpp-radical doesn't keep the Tilemap hooks: no IL calls them, and [RequiredByNativeCode] (on
#   GetTileAnimationDataRef) doesn't root anything either. Without trim the rows are listed with no invoker
#   ("null invoker"); a preserve list fixes that for the by-value hooks.
# - The by-ref GetTileAnimationDataRef has no invoker even when preserved: the backend's typed invokers refuse by-ref
#   parameters (CanEmitTypedInvoker in tools/dn2cpp-radical/RadicalBackend.cs).
# - --trim-reflection keeps only icalls in UnityEngine.*Module classes: the rows go ("absent"), and a preserve list
#   doesn't bring them back.
# The engine then draws the tilemap empty (runtime/bindings/tilemap.cpp logs it once). Remove an entry when the
# pipeline keeps the member.
TILEMAP_HOOKS = [(TB, "GetTileDataNoRef"), (TB, "GetTileAnimationDataNoRef"), (TB, "GetTileAnimationDataRef"),
                 (ITM, "SetTilemapInstance")]
EXPECTED = {}
for _ti, _m in TILEMAP_HOOKS:
    EXPECTED[(NO_TRIM, _ti, _m)] = NULL
    EXPECTED[(TRIM, _ti, _m)] = ABSENT
    EXPECTED[(TRIM_PL, _ti, _m)] = ABSENT
EXPECTED[(NO_TRIM_PL, TB, "GetTileAnimationDataRef")] = NULL


class Fail(Exception):
    pass


def clean_env():
    return {k: v for k, v in os.environ.items() if k.lower() not in ("http_proxy", "https_proxy", "all_proxy")}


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


def method_rows(gen, ti, method):
    pat = re.compile(r'^\s*\{ "' + re.escape(method) + r'", &' + re.escape(ti) + r",")
    return [ln for ln in gen.splitlines() if pat.match(ln)]


def method_state(gen, ti, method):
    rows = method_rows(gen, ti, method)
    if not rows:
        return ABSENT
    return OK if all("_rad_inv_" in ln for ln in rows) else NULL


def field_state(gen, ti, field):
    pat = re.compile(r'^\s*\{ "' + re.escape(field) + r'", &\w+, &' + re.escape(ti) + r",")
    rows = [ln for ln in gen.splitlines() if pat.match(ln)]
    if not rows:
        return ABSENT
    return NULL if any("kRadicalInvalidFieldOffset" in ln for ln in rows) else OK


def has_definition(text, name_re):
    """A function definition (a parameter list followed by a body), not just its forward declaration."""
    return re.search(name_re + r"\([^;{)]*\)\s*\{", text) is not None


def check(mode, ti, member, state, kind):
    """One PASS/XFAIL/XPASS/FAIL line; returns the failures it adds."""
    want = EXPECTED.get((mode, ti, member))
    what = f"[{mode}] {ti[3:]}.{member}"
    if want is None:
        ok = state == OK
        print(f"{'PASS' if ok else 'FAIL'}: {what} has {kind}{'' if ok else f' ({state})'}")
        return 0 if ok else 1
    if state == want:
        print(f"XFAIL: {what} has {kind} (known gap: {state})")
        return 0
    if state == OK:
        print(f"XPASS: {what} has {kind}: the gap is closed, remove it from EXPECTED")
    else:
        print(f"FAIL: {what}: expected the known gap '{want}', got '{state}'")
    return 1


def transpile_and_check(p, cli, fw_dir, run_dir, dlls):
    core, tilemap, game = dlls
    failures = 0
    (run_dir / "preserve.txt").write_text(PRESERVE, encoding="utf-8")
    for mode, trim, preserve in MODES:
        out = run_dir / ("cpp-" + re.sub(r"[^a-z]+", "-", mode).strip("-"))
        out.mkdir()
        cmd = [p.dotnet, "--fx-version", fw_dir.name, cli, game, "-o", out, "--auto-ref", "--no-ildiet",
               "-r", core, "-r", tilemap, "--root-assembly", "Game"]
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
        # The game tile's overrides are what the hooks dispatch to (the engine never invokes them by name): their
        # bodies are defined, for the vtable.
        for method in ("GetTileData", "GetTileAnimationData"):
            ok = has_definition(gen + "\n" + header, r"\bGrassTile_" + method + r"_m\d+")
            print(f"{'PASS' if ok else 'FAIL'}: [{mode}] Game.GrassTile.{method} is defined")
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
    if not csc:
        print("SKIP: no .NET Framework csc.exe under %WINDIR%")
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
                           ("Game.cs", GAME_CS)):
            (run_dir / name).write_text(text, encoding="utf-8")
        dlls = []
        for name, refs in (("UnityEngine.CoreModule", []), ("UnityEngine.TilemapModule", ["UnityEngine.CoreModule"]),
                           ("Game", ["UnityEngine.CoreModule", "UnityEngine.TilemapModule"])):
            out = run_dir / f"{name}.dll"
            run([csc, "-nologo", "-target:library", f"-out:{out}", *[f"-r:{run_dir / r}.dll" for r in refs],
                 run_dir / f"{name}.cs"], f"csc {name}.cs", CSC_TIMEOUT)
            dlls.append(out)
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

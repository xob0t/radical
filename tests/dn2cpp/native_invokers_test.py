"""ctest native_invokers: the methods Unity's native side calls get a reflection invoker in a dn2cpp build.

Radical calls them through il2cpp_runtime_invoke: MonoBehaviour messages (Awake, Update, OnEnable, the uGUI hierarchy
messages), Tilemap's [RequiredByNativeCode] hooks (TileBase.GetTileDataNoRef and GetTileAnimationDataNoRef,
ITilemap.SetTilemapInstance) and a game tile's GetTileData override behind them. A method-table row without an invoker
makes il2cpp_runtime_invoke return null with no exception (runtime/dn2cpp/dn2cpp_radical.cpp), so managed::invoke
reports success and the hook silently does nothing; a missing row makes the engine's lookup fail. Here either one fails.

A tiny synthetic fixture (stub UnityEngine.CoreModule and UnityEngine.TilemapModule, and a game assembly) is compiled
with the .NET Framework's csc and transpiled with tools/dn2cpp-radical as tools/recovered/build.py does (--auto-ref
--no-ildiet --root-assembly Game), with --trim-reflection off and on. Only the generated C++ is read: nothing is
compiled, so it runs in seconds once the transpiler is built.

Known gaps (EXPECTED_GAPS) are reported as XFAIL and don't fail the test; one that starts passing fails it (XPASS), so
the list stays true. Exit 77 (ctest SKIP_RETURN_CODE) when csc, the dn2cpp checkout or .NET 11 isn't there.

    python -I tests/dn2cpp/native_invokers_test.py [--work DIR]
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "recovered"))
import build  # noqa: E402

SKIP = 77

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
    public sealed class Sprite : Object {}
    public struct Vector3Int { public int m_X, m_Y, m_Z; }
    public struct Color { public float r, g, b, a; }
}
"""

# The shape of Unity 6000.3's TilemapModule hooks: private or internal, called by no IL, [RequiredByNativeCode].
TILEMAP_CS = r"""
using UnityEngine.Scripting;
namespace UnityEngine.Tilemaps {
    public struct TileData {
        Sprite m_Sprite; Color m_Color; int m_Flags;
        public Sprite sprite { get { return m_Sprite; } set { m_Sprite = value; } }
    }
    public struct TileAnimationData { Sprite[] m_AnimatedSprites; float m_AnimationSpeed; float m_AnimationStartTime; int m_Flags; }
    public sealed class Tilemap : Behaviour {}
    [RequiredByNativeCode]
    public class ITilemap {
        internal Tilemap m_Tilemap;
        internal ITilemap() {}
        [RequiredByNativeCode]
        internal void SetTilemapInstance(Tilemap tilemap) { m_Tilemap = tilemap; }
    }
    [RequiredByNativeCode]
    public abstract class TileBase : ScriptableObject {
        [RequiredByNativeCode]
        public virtual void GetTileData(Vector3Int position, ITilemap tilemap, ref TileData tileData) {}
        [RequiredByNativeCode]
        TileData GetTileDataNoRef(Vector3Int position, ITilemap tilemap) {
            TileData d = default(TileData);
            GetTileData(position, tilemap, ref d);
            return d;
        }
        [RequiredByNativeCode]
        public virtual bool GetTileAnimationData(Vector3Int position, ITilemap tilemap, ref TileAnimationData data) { return false; }
        [RequiredByNativeCode]
        TileAnimationData GetTileAnimationDataNoRef(Vector3Int position, ITilemap tilemap) {
            TileAnimationData d = default(TileAnimationData);
            GetTileAnimationData(position, tilemap, ref d);
            return d;
        }
    }
}
"""

GAME_CS = r"""
using UnityEngine;
using UnityEngine.Tilemaps;
namespace Game {
    public class GrassTile : TileBase {
        public Sprite grass;
        public override void GetTileData(Vector3Int position, ITilemap tilemap, ref TileData tileData) { tileData.sprite = grass; }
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

# (class C++ type-info name, method) pairs the engine invokes by reflection.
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
    ("ti_UnityEngine_Tilemaps_ITilemap", "SetTilemapInstance"),
]
TILEMAP_HOOKS = [h for h in HOOKS if h[0].startswith("ti_UnityEngine_Tilemaps_")]

# What a port lists to keep them (build.py --preserve-list).
PRESERVE = """UnityEngine.Tilemaps.TileBase::GetTileDataNoRef
UnityEngine.Tilemaps.TileBase::GetTileAnimationDataNoRef
UnityEngine.Tilemaps.ITilemap::SetTilemapInstance
"""

# The transpiles: (name, --trim-reflection, --preserve-list).
MODES = [("no trim", False, False), ("--trim-reflection", True, False),
         ("no trim, preserve list", False, True), ("--trim-reflection, preserve list", True, True)]

# Gaps on main, by (mode name, class, method):
# - dn2cpp-radical doesn't root [RequiredByNativeCode] members: no IL calls them, so their bodies aren't emitted and
#   their rows have no invoker;
# - --trim-reflection keeps only icalls in UnityEngine.*Module classes, so the rows go, and a preserve list doesn't
#   bring them back. Rubinite's Vita builds use --trim-reflection.
# The engine then draws the tilemap empty (runtime/bindings/tilemap.cpp logs it once). Remove an entry when the
# pipeline keeps the hook.
EXPECTED_GAPS = {(mode, ti, m) for mode in ("no trim", "--trim-reflection", "--trim-reflection, preserve list")
                 for ti, m in TILEMAP_HOOKS}


def clean_env():
    return {k: v for k, v in os.environ.items() if k.lower() not in ("http_proxy", "https_proxy", "all_proxy")}


def csc(out, src, *refs):
    r = subprocess.run([str(build.CSC), "-nologo", "-target:library", f"-out:{out}", *[f"-r:{x}" for x in refs],
                        str(src)], capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit(f"FAIL: csc {src.name}\n{r.stdout}{r.stderr}")
    return out


def newest_source(dirs):
    newest = 0.0
    for d in dirs:
        for f in d.rglob("*"):
            if f.suffix in (".cs", ".csproj", ".props", ".targets") and "bin" not in f.parts and "obj" not in f.parts:
                newest = max(newest, f.stat().st_mtime)
    return newest


def ensure_cli(dotnet, dn2cpp, proj, cli):
    """Builds tools/dn2cpp-radical when its CLI is missing or older than its sources or the transpiler's."""
    srcs = [proj.parent, Path(dn2cpp) / "src"]
    if cli.is_file() and cli.stat().st_mtime >= newest_source(srcs):
        return
    print(f"> dotnet build {proj.name}", flush=True)
    r = subprocess.run([str(dotnet), "build", str(proj), "-c", "Release", f"-p:Dn2CppRoot={dn2cpp}",
                        "-m:2", "-nodeReuse:false", "-p:UseSharedCompilation=false"],
                       env=clean_env(), capture_output=True, text=True)
    if r.returncode != 0 or not cli.is_file():
        sys.exit(f"FAIL: dotnet build {proj}\n{r.stdout[-4000:]}{r.stderr[-2000:]}")


def method_rows(gen_text, ti, method):
    """The method-table rows of `method` on the class whose type info is `ti`."""
    pat = re.compile(r'^\s*\{ "' + re.escape(method) + r'", &' + re.escape(ti) + r",")
    return [ln for ln in gen_text.splitlines() if pat.match(ln)]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--work", type=Path, default=ROOT / "work" / "tests" / "native-invokers")
    args = ap.parse_args()
    if not build.CSC.is_file():
        print("SKIP: no .NET Framework csc.exe")
        return SKIP
    a = type("A", (), {"arch": "x64", "config": "Release", "backend": "dn2cpp", "dn2cpp": None, "dotnet": None})()
    p = build.Paths(a, None)
    if not p.dn2cpp or not p.dotnet:
        print("SKIP: no dn2cpp checkout (work/dn2cpp, RADICAL_DN2CPP_ROOT) or .NET 11 dotnet (RADICAL_DOTNET)")
        return SKIP
    started = time.monotonic()
    ensure_cli(p.dotnet, p.dn2cpp, p.dn2cpp_project, p.dn2cpp_cli)

    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=True)
    for old in work.iterdir():
        shutil.rmtree(old) if old.is_dir() else old.unlink()
    for name, text in (("UnityEngine.CoreModule.cs", CORE_CS), ("UnityEngine.TilemapModule.cs", TILEMAP_CS),
                       ("Game.cs", GAME_CS)):
        (work / name).write_text(text, encoding="utf-8")
    core = csc(work / "UnityEngine.CoreModule.dll", work / "UnityEngine.CoreModule.cs")
    tilemap = csc(work / "UnityEngine.TilemapModule.dll", work / "UnityEngine.TilemapModule.cs", core)
    game = csc(work / "Game.dll", work / "Game.cs", core, tilemap)

    fw_dir = build.dotnet_framework_dir(p.dotnet, target_major=build._dn2cpp_target_major(p.dn2cpp_project))
    failures = 0
    (work / "preserve.txt").write_text(PRESERVE, encoding="utf-8")
    for mode, trim, preserve in MODES:
        out = work / ("cpp-" + re.sub(r"[^a-z]+", "-", mode).strip("-"))
        out.mkdir()
        cmd = [str(p.dotnet), "--fx-version", fw_dir.name, str(p.dn2cpp_cli), str(game), "-o", str(out),
               "--auto-ref", "--no-ildiet", "-r", str(core), "-r", str(tilemap), "--root-assembly", "Game"]
        if trim:
            cmd.append("--trim-reflection")
        if preserve:
            cmd += ["--preserve-list", str(work / "preserve.txt")]
        r = subprocess.run(cmd, env=clean_env(), capture_output=True, text=True)
        if r.returncode != 0:
            print(f"FAIL: dn2cpp ({mode}) exited {r.returncode}\n{r.stdout[-4000:]}{r.stderr[-2000:]}")
            return 1
        gen = "\n".join(f.read_text(encoding="utf-8", errors="ignore") for f in sorted(out.glob("generated*.cpp")))
        for ti, method in HOOKS:
            rows = method_rows(gen, ti, method)
            ok = bool(rows) and all("_rad_inv_" in ln for ln in rows)
            why = "" if ok else (" (no method-table row)" if not rows else " (row without an invoker)")
            what = f"[{mode}] {ti[3:]}.{method} has an invoker{why}"
            gap = (mode, ti, method) in EXPECTED_GAPS
            if ok and not gap:
                print(f"PASS: {what}")
            elif not ok and gap:
                print(f"XFAIL: {what} (known gap, see EXPECTED_GAPS)")
            elif ok and gap:
                print(f"XPASS: {what}: the gap is closed, remove it from EXPECTED_GAPS")
                failures += 1
            else:
                print(f"FAIL: {what}")
                failures += 1
        # The game tile's override is what GetTileDataNoRef dispatches to (the engine never invokes it by name): its
        # body is emitted, inline in generated.h, for the vtable.
        header = out / "generated.h"
        header_text = header.read_text(encoding="utf-8", errors="ignore") if header.is_file() else ""
        ok = re.search(r"\bGrassTile_GetTileData_m\d+\(t_Game_GrassTile\* a0", gen + header_text) is not None
        print(f"{'PASS' if ok else 'FAIL'}: [{mode}] Game.GrassTile.GetTileData's body is compiled")
        failures += 0 if ok else 1
    print(f"{'FAILED' if failures else 'ok'} ({failures} failures, {time.monotonic() - started:.1f} s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())

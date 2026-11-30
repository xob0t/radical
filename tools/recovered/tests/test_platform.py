"""Tests for the Steam removal: the platform pass (tools/recovered/repairs/Platform.cs) on synthetic IL, and the
ownership check build.py makes before it reads the game. No game file is read and nothing is run against a game.

    python -I -m unittest discover -s tools/recovered/tests -v

- The platform pass, on a synthetic Assembly-CSharp built against a synthetic Steamworks whose every method throws
  (it stands in for nothing: it only gives the game code something to name). After the pass the assembly names
  Steamworks nowhere and has no reference to it, and a harness run with no Steamworks.dll beside it shows the
  behaviour: UnityMain.Start runs Main.main without Steam, initUtils sets STEAM_BUILD and STEAM_DECK false, the
  game's own achievement unlock stays, systemLanguageSteam is systemLanguageStandalone. A drifted game (the Steam
  check written differently) and a Steamworks call no rule covers each fail the pass, which then writes nothing.
- The ownership check: no steam_api64.dll, one radical.exe's check rejects (unsigned, or signed by someone else),
  and Valve's (if RADICAL_TEST_VALVE_DLL or work/plugins/steam_api64.dll holds one) with code that isn't Steam
  build 24040403's; the recover stage refusing before Rewind; the build hashes taken from the right files.

Everything is written under work/tests/.
"""

import hashlib
import os
import shutil
import subprocess
import sys
import unittest
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
TOOLS = HERE.parent
REPO = TOOLS.parents[1]
WORK = REPO / "work"
OUT = WORK / "tests" / "recovered"
sys.path.insert(0, str(TOOLS))
import build  # noqa: E402


def fresh(name):
    d = OUT / name
    if d.exists():
        shutil.rmtree(d)
    d.mkdir(parents=True)
    return d


def valve_dll():
    p = Path(os.environ.get("RADICAL_TEST_VALVE_DLL") or WORK / "plugins" / "steam_api64.dll")
    return p if p.is_file() else None


def paths():
    a = type("A", (), {"port": str(build.default_port()), "unity": None, "game": ".", "arch": "x64", "config": "Release"})
    return build.Paths(a)


# Steamworks.NET's shape, as the game names it; every body throws.
STEAMWORKS = """
namespace Steamworks {
  public static class SteamUserStats {
    public static bool SetAchievement(string name) { throw new System.NotSupportedException(); }
    public static bool SetStat(string name, int value) { throw new System.NotSupportedException(); }
    public static bool StoreStats() { throw new System.NotSupportedException(); }
  }
  public static class SteamFriends {
    public static string GetPersonaName() { throw new System.NotSupportedException(); }
  }
  public static class InteropHelp {
    public static void TestIfAvailableClient() { throw new System.NotSupportedException(); }
    public static string PtrToStringUTF8(System.IntPtr p) { throw new System.NotSupportedException(); }
  }
  public static class CSteamAPIContext {
    public static System.IntPtr GetSteamUtils() { throw new System.NotSupportedException(); }
    public static System.IntPtr GetSteamApps() { throw new System.NotSupportedException(); }
  }
  public static class NativeMethods {
    public static bool ISteamUtils_IsSteamRunningOnSteamDeck(System.IntPtr p) { throw new System.NotSupportedException(); }
    public static System.IntPtr ISteamApps_GetCurrentGameLanguage(System.IntPtr p) { throw new System.NotSupportedException(); }
    public static bool ISteamApps_BIsDlcInstalled(System.IntPtr p, uint id) { throw new System.NotSupportedException(); }
  }
  public static class SteamAPI {
    public static bool InitEx() { throw new System.NotSupportedException(); }
    public static bool RestartAppIfNecessary(uint id) { throw new System.NotSupportedException(); }
  }
  public struct SteamLeaderboard_t { public ulong m; }
  public struct GameOverlayActivated_t { public byte m; }
  public struct LeaderboardFindResult_t { public SteamLeaderboard_t h; }
  public struct LeaderboardScoreUploaded_t { public int m; }
  public struct LeaderboardScoresDownloaded_t { public int m; }
  public delegate void SteamAPIWarningMessageHook_t(int severity, System.Text.StringBuilder text);
  public sealed class Callback<T> {
    public delegate void DispatchDelegate(T param);
    public static Callback<T> Create(DispatchDelegate d) { throw new System.NotSupportedException(); }
  }
  public sealed class CallResult<T> {
    public delegate void APIDispatchDelegate(T param, bool failure);
    public static CallResult<T> Create(APIDispatchDelegate d) { throw new System.NotSupportedException(); }
  }
}
"""

# The game's Steam code, as Rewind's output and the port's repairs leave it (the shapes Platform.cs's rules name).
# DRIFT: UnityMain.Start checks Steam another way. EXTRA: a Steamworks call no rule covers. OVERLOAD: a setSteamDeck(int)
# beside setSteamDeck(). SIGDRIFT: setSteamDeck takes an int. ATTRS: Steamworks types in attribute arguments.
GAME = """
using System.Collections.Generic;
using Steamworks;
namespace AOT { public class MonoPInvokeCallbackAttribute : System.Attribute { public MonoPInvokeCallbackAttribute(System.Type t) {} } }
public class TypesAttribute : System.Attribute { public TypesAttribute(System.Type[] t) {} }
public class BoxAttribute : System.Attribute { public BoxAttribute(object o) {} public object[] Many; }
#if ATTRS
// Steamworks types inside attribute arguments: a Type[], a boxed typeof, and an object[] named argument.
[Types(new[] { typeof(SteamLeaderboard_t) })] public class TaggedArray {}
[Box(typeof(GameOverlayActivated_t))] public class TaggedBoxed {}
[Box(1, Many = new object[] { 2, typeof(LeaderboardFindResult_t) })] public class TaggedNamed {}
#endif
namespace com.twissgreen.engine.utils {
  public static class Utils {
    public static bool CONSOLE_BUILD, STEAM_BUILD, STEAM_DECK, VIBRATION_BUILD;
    public static int language = -2;
    public static void initUtils() {
      STEAM_BUILD = true;
      InteropHelp.TestIfAvailableClient();
      STEAM_DECK = NativeMethods.ISteamUtils_IsSteamRunningOnSteamDeck(CSteamAPIContext.GetSteamUtils());
      VIBRATION_BUILD = true;
    }
#if SIGDRIFT
    public static void setSteamDeck(int v) {
#else
    public static void setSteamDeck() {
#endif
      InteropHelp.TestIfAvailableClient();
      STEAM_DECK = NativeMethods.ISteamUtils_IsSteamRunningOnSteamDeck(CSteamAPIContext.GetSteamUtils());
    }
#if OVERLOAD
    // Not Steam's: the stub rule names setSteamDeck() by its signature and leaves this one alone.
    public static void setSteamDeck(int v) { STEAM_DECK = v != 0; }
#endif
    public static int systemLanguageSteam() {
      InteropHelp.TestIfAvailableClient();
      string s = InteropHelp.PtrToStringUTF8(NativeMethods.ISteamApps_GetCurrentGameLanguage(CSteamAPIContext.GetSteamApps()));
      if (s == "english") return 0;
      return systemLanguageStandalone();
    }
    public static int systemLanguageStandalone() { return 7; }
  }
}
namespace com.twissgreen.unity {
  public class LeaderboardState { public string Name; public SteamLeaderboard_t Handle; public int[] topTenScore = new int[10]; }
  public class SteamManager {
    public bool m_bInitialized;
    static SteamManager s_instance;
    static Dictionary<string, LeaderboardState> _boards = new Dictionary<string, LeaderboardState>();
    static List<CallResult<LeaderboardFindResult_t>> _pendingFinds = new List<CallResult<LeaderboardFindResult_t>>();
    static List<CallResult<LeaderboardScoreUploaded_t>> _pendingUploads = new List<CallResult<LeaderboardScoreUploaded_t>>();
    static List<CallResult<LeaderboardScoresDownloaded_t>> _pendingDownloads = new List<CallResult<LeaderboardScoresDownloaded_t>>();
    Callback<GameOverlayActivated_t> m_GameOverlayActivated;
    SteamAPIWarningMessageHook_t m_SteamAPIWarningMessageHook;
    public static SteamManager getInstance() { if (s_instance == null) s_instance = new SteamManager(); return s_instance; }
    [AOT.MonoPInvokeCallback(typeof(SteamAPIWarningMessageHook_t))]
    static void SteamAPIDebugTextHook(int severity, System.Text.StringBuilder text) { }
    void Awake() {
      if (SteamAPI.RestartAppIfNecessary(1)) { System.Environment.Exit(1); return; }
      m_bInitialized = SteamAPI.InitEx();
      if (!m_bInitialized) System.Environment.Exit(1);
    }
    void OnEnable() {
      m_GameOverlayActivated = Callback<GameOverlayActivated_t>.Create(OnGameOverlayActivated);
      m_SteamAPIWarningMessageHook = SteamAPIDebugTextHook;
    }
    void OnGameOverlayActivated(GameOverlayActivated_t p) { }
    public static bool FindLeaderboard(string name) {
      var cr = CallResult<LeaderboardFindResult_t>.Create((r, f) => { _boards[name] = new LeaderboardState { Handle = r.h }; });
      _pendingFinds.Add(cr);
      return true;
    }
    public static string persona() { return SteamFriends.GetPersonaName(); }
  }
  public class UnityMain {
#if DRIFT
    public void Start() { SteamManager m = SteamManager.getInstance(); if (m == null || !m.m_bInitialized) return; com.bitmapbureau.terminator.Main.main(); }
#else
    // SHAPER rewrites it in Rewind's shape of `if (!SteamManager.getInstance().m_bInitialized) return; Main.main();`
    public void Start() { SteamManager.getInstance(); com.bitmapbureau.terminator.Main.main(); }
#endif
    public bool dlcSteamFound(int id) { InteropHelp.TestIfAvailableClient(); return NativeMethods.ISteamApps_BIsDlcInstalled(CSteamAPIContext.GetSteamApps(), (uint)id); }
  }
  public static class Platform {
    public static void awardTrophy(int id, int x) { string n = (id + 1) + "_ACHIEVEMENT"; if (n == null) return; SteamUserStats.SetAchievement(n); SteamUserStats.StoreStats(); }
    public static void mapTrophiesAndAward(int id, int x) { if (id == -1) return; string n = (id + 1) + "_ACHIEVEMENT"; SteamUserStats.SetAchievement(n); SteamUserStats.StoreStats(); }
    public static void sendEventTotalKills(int kills, int x) { SteamUserStats.SetStat("total_kills", kills); }
    public static void sendEventCompleteGame(int time, int count) { SteamUserStats.SetStat("quickest_completion_time", time); SteamUserStats.SetStat("total_completions", count); }
#if EXTRA
    public static string who() { return SteamFriends.GetPersonaName(); }
#endif
  }
}
namespace com.bitmapbureau.terminator { public class Main { public static bool started; public static void main() { started = true; } } }
namespace com.bitmapbureau.terminator.ui {
  public static class Achievements {
    public static bool[] unlocked = new bool[4];
    public static int banners;
    public static void unlock(int id, int x) {
      if (unlocked[id]) return;
      unlocked[id] = true;
      if (!com.twissgreen.engine.utils.Utils.STEAM_BUILD) banners++;
      string n = (id + 1) + "_ACHIEVEMENT";
      SteamUserStats.SetAchievement(n);
      SteamUserStats.StoreStats();
    }
  }
}
namespace com.bitmapbureau.terminator.game {
  public static class Game {
    public static void storyModeCompleted() { SteamUserStats.SetStat("story_a", 1); SteamUserStats.SetStat("story_b", 2); }
  }
}
"""

# Writes UnityMain.Start as Rewind recovers it from the game (`m_bInitialized == 0`, then brtrue past the start-up),
# which csc doesn't emit: "plain". "reversed" is the check the other way round (`if (m_bInitialized) return;`,
# brfalse), and "swapped" keeps the instructions but swaps the arms (the branch goes to Main.main, the fall-through
# returns). Both must fail the pass.
SHAPER = """
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;
static class S {
  static int Main(string[] a) {
    var m = ModuleDefinition.ReadModule(a[0]);
    var start = m.GetType("com.twissgreen.unity.UnityMain").Methods.Single(x => x.Name == "Start");
    var get = m.GetType("com.twissgreen.unity.SteamManager").Methods.Single(x => x.Name == "getInstance");
    var flag = m.GetType("com.twissgreen.unity.SteamManager").Fields.Single(x => x.Name == "m_bInitialized");
    var main = m.GetType("com.bitmapbureau.terminator.Main").Methods.Single(x => x.Name == "main");
    start.Body = new MethodBody(start);
    var il = start.Body.GetILProcessor();
    Instruction end = il.Create(OpCodes.Nop), call = il.Create(OpCodes.Call, main);
    il.Emit(OpCodes.Nop);
    il.Emit(OpCodes.Call, get);
    il.Emit(OpCodes.Ldfld, flag);
    il.Emit(OpCodes.Ldc_I4_0);
    il.Emit(OpCodes.Ceq);
    if (a[2] == "swapped") {
      il.Emit(OpCodes.Brtrue_S, call);
      il.Emit(OpCodes.Nop);
      il.Emit(OpCodes.Ret);
    } else {
      il.Emit(a[2] == "reversed" ? OpCodes.Brfalse_S : OpCodes.Brtrue_S, end);
      il.Emit(OpCodes.Nop);
    }
    il.Append(call);
    il.Append(end);
    il.Emit(OpCodes.Ret);
    m.Write(a[1]);
    return 0;
  }
}
"""

# Runs the passed assembly with no Steamworks.dll beside it; prints what it saw.
HARNESS = """
using com.twissgreen.engine.utils;
using com.twissgreen.unity;
using com.bitmapbureau.terminator.ui;
static class H {
  static int Main() {
    new UnityMain().Start();
    Utils.initUtils();
    Achievements.unlock(2, 0);
    Platform.sendEventTotalKills(5, 0);
    com.bitmapbureau.terminator.game.Game.storyModeCompleted();
    Platform.awardTrophy(1, 0);
    System.Console.WriteLine("started=" + com.bitmapbureau.terminator.Main.started + " steam_build=" + Utils.STEAM_BUILD + " steam_deck=" + Utils.STEAM_DECK +
      " vibration=" + Utils.VIBRATION_BUILD + " unlocked=" + Achievements.unlocked[2] + " banners=" + Achievements.banners +
      " language=" + Utils.systemLanguageSteam() + " dlc=" + new UnityMain().dlcSteamFound(3) +
      " instance=" + (SteamManager.getInstance() == null ? "null" : "set"));
    return 0;
  }
}
"""


class PlatformPass(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.p = paths()
        cls.exe = cls.p.bin / "RecoveredRepairs" / "RecoveredRepairs.exe"
        if not cls.exe.is_file() or not cls.p.csc.is_file():
            raise unittest.SkipTest("RecoveredRepairs.exe isn't built (build.py repair)")
        cls.dir = fresh("platform")
        (cls.dir / "Steamworks.cs").write_text(STEAMWORKS, encoding="utf-8")
        (cls.dir / "Game.cs").write_text(GAME, encoding="utf-8")
        (cls.dir / "H.cs").write_text(HARNESS, encoding="utf-8")
        (cls.dir / "Shaper.cs").write_text(SHAPER, encoding="utf-8")
        cls.csc(cls.dir / "Steamworks.dll", cls.dir / "Steamworks.cs")
        shutil.copy2(cls.p.cecil, cls.dir)
        cls.csc(cls.dir / "Shaper.exe", cls.dir / "Shaper.cs", f"-r:{cls.dir / 'Mono.Cecil.dll'}")
        # variant: (define, the shape SHAPER gives UnityMain.Start; None keeps csc's)
        variants = {"plain": (None, "plain"), "drift": ("DRIFT", None), "extra": ("EXTRA", "plain"),
                    "reversed": (None, "reversed"), "swapped": (None, "swapped"), "overload": ("OVERLOAD", "plain"),
                    "sigdrift": ("SIGDRIFT", "plain"), "attrs": ("ATTRS", "plain")}
        for variant, (define, shape) in variants.items():
            d = cls.dir / variant
            d.mkdir()
            shutil.copy2(cls.dir / "Steamworks.dll", d)
            raw = (d / "csc" if shape else d) / "Assembly-CSharp.dll"  # the assembly's name is the file's
            raw.parent.mkdir(exist_ok=True)
            cls.csc(raw, cls.dir / "Game.cs", f"-r:{d / 'Steamworks.dll'}", *([f"-define:{define}"] if define else []))
            if shape:
                r = subprocess.run([str(cls.dir / "Shaper.exe"), str(raw), str(d / "Assembly-CSharp.dll"), shape],
                                   capture_output=True, text=True, cwd=d, timeout=60)
                assert r.returncode == 0, r.stdout + r.stderr
                shutil.rmtree(raw.parent)

    @classmethod
    def csc(cls, out, src, *extra):
        target = "-target:exe" if str(out).endswith(".exe") else "-target:library"
        r = subprocess.run([str(cls.p.csc), "-nologo", "-optimize+", target, f"-out:{out}", *extra, str(src)],
                           capture_output=True, text=True)
        assert r.returncode == 0, r.stdout

    def run_pass(self, variant):
        d = self.dir / variant
        out = d / "out"
        if out.exists():
            shutil.rmtree(out)
        out.mkdir()
        r = subprocess.run([str(self.exe), "platform", str(d / "Assembly-CSharp.dll"), str(out / "Assembly-CSharp.dll")],
                           capture_output=True, text=True)
        return r.returncode, r.stdout, out / "Assembly-CSharp.dll"

    def refs(self, dll):
        r = subprocess.run([str(self.exe), "refs", str(dll), "Steamworks"], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout)
        return r.stdout.strip()

    def test_input_names_steamworks(self):
        self.assertNotIn(" 0 members at 0 sites", self.refs(self.dir / "plain" / "Assembly-CSharp.dll"))

    def test_pass_removes_every_reference(self):
        rc, out, dll = self.run_pass("plain")
        self.assertEqual(rc, 0, out)
        self.assertEqual(self.refs(dll), "Steamworks: 0 members at 0 sites in 0 methods; 0 other references")
        self.assertIn("PLATFORM assembly reference Steamworks", out)
        self.assertIn("PLATFORM prune field com.twissgreen.unity.LeaderboardState::Handle", out)
        self.assertIn("PLATFORM prune attribute [AOT.MonoPInvokeCallbackAttribute]", out)
        self.assertNotIn(b"Steamworks", dll.read_bytes())

    def test_behaviour_without_steamworks(self):
        rc, out, dll = self.run_pass("plain")
        self.assertEqual(rc, 0, out)
        harness = dll.parent / "H.exe"
        self.csc(harness, self.dir / "H.cs", f"-r:{dll}")
        self.assertFalse((dll.parent / "Steamworks.dll").exists())
        r = subprocess.run([str(harness)], capture_output=True, text=True, cwd=dll.parent, timeout=60)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(r.stdout.strip(), "started=True steam_build=False steam_deck=False vibration=True unlocked=True "
                                           "banners=1 language=7 dlc=False instance=null")

    def test_drifted_game_fails(self):
        rc, out, dll = self.run_pass("drift")
        self.assertEqual(rc, 1, out)
        self.assertIn("platform sequence in com.twissgreen.unity.UnityMain::Start: 0 matches", out)
        self.assertFalse(dll.exists())

    def test_reversed_condition_fails(self):
        # `if (m_bInitialized) return;`: made true, the game would never start. The pinned brtrue doesn't match.
        rc, out, dll = self.run_pass("reversed")
        self.assertEqual(rc, 1, out)
        self.assertIn("platform sequence in com.twissgreen.unity.UnityMain::Start: 0 matches", out)
        self.assertFalse(dll.exists())

    def test_swapped_arms_fail(self):
        # The same instructions, but the branch goes to Main.main and the fall-through returns: the continuation
        # check sees that true wouldn't reach Main.main.
        rc, out, dll = self.run_pass("swapped")
        self.assertEqual(rc, 1, out)
        self.assertIn("platform sequence in com.twissgreen.unity.UnityMain::Start: doesn't reach "
                      "call System.Void com.bitmapbureau.terminator.Main::main() with 1", out)
        self.assertFalse(dll.exists())

    def test_overload_left_alone(self):
        rc, out, dll = self.run_pass("overload")
        self.assertEqual(rc, 0, out)
        self.assertIn("PLATFORM stub com.twissgreen.engine.utils.Utils::setSteamDeck()", out.splitlines())
        self.assertNotIn("setSteamDeck(Int32)", out)
        dump = subprocess.run([str(self.p.ildump), str(dll), "Utils::setSteamDeck(Int32)"], capture_output=True, text=True)
        self.assertIn("stsfld System.Boolean com.twissgreen.engine.utils.Utils::STEAM_DECK", dump.stdout)

    def test_changed_signature_fails(self):
        rc, out, dll = self.run_pass("sigdrift")
        self.assertEqual(rc, 1, out)
        self.assertIn("platform stub System.Void com.twissgreen.engine.utils.Utils::setSteamDeck(): NO MATCH; "
                      "com.twissgreen.engine.utils.Utils has System.Void com.twissgreen.engine.utils.Utils::setSteamDeck(System.Int32)", out)
        self.assertFalse(dll.exists())

    def test_attribute_arguments_fail(self):
        # Before the pass: refs sees all three. The pass doesn't prune attributes on types, so it must refuse.
        tsv = self.dir / "attrs" / "refs.tsv"
        r = subprocess.run([str(self.exe), "refs", str(self.dir / "attrs" / "Assembly-CSharp.dll"), "Steamworks", str(tsv)],
                           capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout)
        found = tsv.read_text(encoding="utf-8")
        rc, out, dll = self.run_pass("attrs")
        self.assertEqual(rc, 1, out)
        for owner, attribute in (("TaggedArray", "TypesAttribute"), ("TaggedBoxed", "BoxAttribute"), ("TaggedNamed", "BoxAttribute")):
            self.assertIn(f"attribute\t{owner} [{attribute}]", found)
            self.assertIn(f"still names Steamworks: attribute\t{owner} [{attribute}]", out)
        self.assertFalse(dll.exists())

    def test_closure(self):
        # What build.py --rewind-output copies: the named assembly and what it references, not the rest.
        d = self.dir / "closure"
        if d.exists():
            shutil.rmtree(d)
        d.mkdir()
        shutil.copy2(self.dir / "plain" / "Assembly-CSharp.dll", d)
        shutil.copy2(self.dir / "Steamworks.dll", d)
        shutil.copy2(self.dir / "Steamworks.dll", d / "Unrelated.dll")
        r = subprocess.run([str(self.exe), "closure", str(d), "Assembly-CSharp"], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout)
        self.assertEqual(r.stdout.splitlines(), ["Assembly-CSharp", "Steamworks", "missing mscorlib"])

    def test_uncovered_call_fails(self):
        rc, out, dll = self.run_pass("extra")
        self.assertEqual(rc, 1, out)
        self.assertIn("still names Steamworks: Steamworks.SteamFriends::GetPersonaName() in com.twissgreen.unity.Platform::who()", out)
        self.assertFalse(dll.exists())


class OwnershipCheck(unittest.TestCase):
    """build.check_game on synthetic game folders. Only radical.exe's own check decides about steam_api64.dll."""

    def game(self, name, steam=None, code=(b"MZ code", b"metadata")):
        root = fresh(name) / "game"
        plugins = root / build.GAME_DATA / "Plugins" / "x86_64"
        plugins.mkdir(parents=True)
        if steam:
            shutil.copy2(steam, plugins / "steam_api64.dll")
        meta = root / build.GAME_DATA / "il2cpp_data" / "Metadata"
        meta.mkdir(parents=True)
        (root / "GameAssembly.dll").write_bytes(code[0])
        (meta / "global-metadata.dat").write_bytes(code[1])
        return root

    def refused(self, game, text):
        with self.assertRaises(build.Refused) as e:
            build.check_game(game)
        self.assertIn(text, str(e.exception))

    def test_no_steam_api(self):
        self.refused(self.game("own-none"), "steam_api64.dll")

    def test_unsigned(self):
        if not build.RADICAL_EXE.is_file():
            self.skipTest("no build/radical.exe")
        self.refused(self.game("own-unsigned", build.RADICAL_EXE), "is not Valve's")

    def test_other_signer(self):
        other = paths().variation / "baselib.dll"  # Unity's, validly signed by Unity Technologies
        if not build.RADICAL_EXE.is_file() or not other.is_file():
            self.skipTest("no build/radical.exe or no signed non-Valve DLL")
        self.refused(self.game("own-other", other), "is not Valve's")

    def test_without_radical_exe(self):
        with mock.patch.object(build, "RADICAL_EXE", OUT / "no-such-radical.exe"):
            self.refused(self.game("own-noexe", paths().variation / "baselib.dll"), "to check it with")

    def test_valve_but_other_build(self):
        src = valve_dll()
        if not build.RADICAL_EXE.is_file() or not src:
            self.skipTest("no build/radical.exe or no Valve steam_api64.dll")
        self.refused(self.game("own-otherbuild", src), "not the build the rules were written for")

    def test_build_hashes(self):
        game = self.game("own-hashes", code=(b"dll bytes", b"metadata bytes"))
        h = lambda b: hashlib.sha256(b).hexdigest()
        with self.assertRaises(build.Refused):
            build.game_build(game)
        with mock.patch.dict(build.KNOWN_BUILDS, {(h(b"dll bytes"), h(b"metadata bytes")): "synthetic"}):
            self.assertEqual(build.game_build(game), "synthetic")
        with mock.patch.dict(build.KNOWN_BUILDS, {(h(b"metadata bytes"), h(b"dll bytes")): "swapped"}):
            with self.assertRaises(build.Refused):
                build.game_build(game)

    def test_valve_check_comes_first(self):
        # Matching code doesn't help when steam_api64.dll fails.
        game = self.game("own-order", build.RADICAL_EXE if build.RADICAL_EXE.is_file() else None, code=(b"a", b"b"))
        h = lambda b: hashlib.sha256(b).hexdigest()
        with mock.patch.dict(build.KNOWN_BUILDS, {(h(b"a"), h(b"b")): "synthetic"}):
            with self.assertRaises(build.Refused):
                build.check_game(game)

    def test_valve_dll_passes(self):
        src = valve_dll()
        if not build.RADICAL_EXE.is_file() or not src:
            self.skipTest("no build/radical.exe or no Valve steam_api64.dll")
        ok, why = build.valve_signed(src)
        self.assertTrue(ok, why)
        self.assertEqual(why, f"{src}: {build.VALVE_OK}")

    def test_check_output(self):
        # Only exit 0 with radical.exe's own pass line counts. A wrapper that exits 0 and prints nothing, or prints
        # something else, a timeout and a launch error are refusals.
        dll = OUT / "some" / "steam_api64.dll"
        done = lambda code, out: subprocess.CompletedProcess([], code, out, "")
        cases = [
            (done(0, ""), False, "printed ''"),
            (done(0, f"{dll}: valid signature, but the signer's organization is 'X', not Valve Corp.\n"), False, "not "),
            (done(0, f"{dll}: {build.VALVE_OK}\nextra\n"), False, "printed"),
            (done(0, f"{OUT / 'other.dll'}: {build.VALVE_OK}\n"), False, "printed"),
            (done(1, f"{dll}: {build.VALVE_OK}\n"), False, build.VALVE_OK),
            (done(1, ""), False, "exit 1, no output"),
            (subprocess.TimeoutExpired("radical.exe", build.CHECK_TIMEOUT), False, "no answer"),
            (OSError("bad exe"), False, "didn't start"),
            (done(0, f"{dll}: {build.VALVE_OK}\n"), True, build.VALVE_OK),
        ]
        with mock.patch.object(build, "RADICAL_EXE", Path(__file__)):
            for result, ok, text in cases:
                with self.subTest(result=result):
                    def fake(cmd, **kw):
                        self.assertEqual(kw.get("timeout"), build.CHECK_TIMEOUT)
                        if isinstance(result, BaseException):
                            raise result
                        return result
                    with mock.patch.object(build.subprocess, "run", fake):
                        got, why = build.valve_signed(dll)
                    self.assertEqual(got, ok, why)
                    self.assertIn(text, why)

    def test_rewind_reads_the_checked_pair(self):
        # A stale copy under a shorter path in the game folder: given the folder, Rewind would pick it. It must be
        # given the two files the check hashed, and its log must say it read them.
        game = self.game("own-pair", Path(__file__), code=(b"real dll", b"real metadata"))  # valve_signed is faked
        stale = game / "a"
        stale.mkdir()
        (stale / "GameAssembly.dll").write_bytes(b"stale dll")
        (stale / "global-metadata.dat").write_bytes(b"stale metadata")
        h = lambda b: hashlib.sha256(b).hexdigest()
        p = paths()
        p.game = game
        p.rewind_exe = Path(__file__)  # exists; never run
        p.root = OUT / "own-pair" / "recovered"
        p.rewind_out = p.root / "rewind"
        p.root.mkdir(parents=True)
        seen = []

        def fake_run(cmd, out=None, **kw):
            seen.append([str(c) for c in cmd])
            Path(out).write_text(f"binary:   {game / 'GameAssembly.dll'} (0.0 MB)\n"
                                 f"metadata: {stale / 'global-metadata.dat'} (0.0 MB)\n", encoding="utf-8")
            return 0

        a = type("A", (), {"rewind_output": None})
        with mock.patch.dict(build.KNOWN_BUILDS, {(h(b"real dll"), h(b"real metadata")): "synthetic"}), \
                mock.patch.object(build, "valve_signed", lambda dll: (True, "test")), \
                mock.patch.object(build, "run", fake_run), mock.patch.object(build, "WORK", OUT):
            with self.assertRaises(SystemExit) as e:
                build.stage_recover(p, a)
        dll, meta = build.game_files(game.resolve())
        self.assertTrue(seen, str(e.exception))
        cmd = seen[0]
        self.assertEqual(cmd[1:5], ["decompile", str(dll), "--metadata", str(meta)])
        self.assertNotIn(str(game.resolve()), cmd[5:])
        # The fake log names the stale metadata: refused, and the output removed.
        self.assertIn("refusing Rewind's output", str(e.exception))
        self.assertIn(str(stale / "global-metadata.dat"), str(e.exception))
        self.assertFalse(p.rewind_out.exists())

    def test_rewind_output_in_game_refused(self):
        game = self.game("own-cache")
        cache = game / "rewind" / "assemblies"
        cache.mkdir(parents=True)
        for n in build.GAME_ASSEMBLIES:
            (cache / f"{n}.dll").write_bytes(b"x")
        for src in (game, cache, Path(str(cache).upper())):
            with self.assertRaises(build.Refused) as e:
                build.cached_assemblies(src, game)
            self.assertIn("inside the game install", str(e.exception))
        outside = fresh("own-cache-ok")
        for n in build.GAME_ASSEMBLIES + ["Other"]:
            (outside / f"{n}.dll").write_bytes(b"x")
        src, files = build.cached_assemblies(outside, game)
        self.assertEqual(sorted(files), sorted(build.GAME_ASSEMBLIES + ["Other"]))
        self.assertTrue(all(f.parent == src for f in files.values()))

    def test_rewind_output_link_refused(self):
        game = self.game("own-link")
        cache = fresh("own-link-cache")
        elsewhere = fresh("own-link-elsewhere")
        for n in build.GAME_ASSEMBLIES:
            (cache / f"{n}.dll").write_bytes(b"x")
        (elsewhere / "Evil.dll").write_bytes(b"x")
        try:
            os.symlink(elsewhere / "Evil.dll", cache / "Evil.dll")
        except OSError:
            # Without the symlink privilege: a junction, which any user may make, named like a DLL.
            import _winapi
            _winapi.CreateJunction(str(elsewhere), str(cache / "Evil.dll"))
        with self.assertRaises(build.Refused) as e:
            build.cached_assemblies(cache, game)
        self.assertIn("outside", str(e.exception))

    def test_recover_stage_refuses(self):
        game = self.game("own-recover", build.RADICAL_EXE if build.RADICAL_EXE.is_file() else None)
        env = dict(os.environ, RADICAL_T2D_PORT=str(OUT / "no-port"))
        r = subprocess.run([sys.executable, "-I", str(TOOLS / "build.py"), "recover", "--game", str(game)],
                           capture_output=True, text=True, env=env, timeout=120)
        self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("refusing to read the game", r.stdout + r.stderr)
        self.assertNotIn("no Rewind", r.stdout + r.stderr)


if __name__ == "__main__":
    unittest.main()

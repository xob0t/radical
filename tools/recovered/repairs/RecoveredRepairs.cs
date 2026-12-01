using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using Mono.Cecil;
using Repairs;

// Radical's driver for the repair engine a game pack names (docs/game-pack.md; the engine's Engine, Edit, IL, Support,
// Expr, KnownBits and Patterns, MIT). tools/recovered/build.py compiles it with that engine, the pack's rules and the
// pack's passes. It runs the engine on Rewind's IL as Rewind wrote it and writes the result with no retargeting:
// Radical keeps Unity 6's engine and class libraries.
//
//   RecoveredRepairs apply <assembly name> <in.dll> <out.dll> [<gate list>] [options]
//       The rules for that assembly, then the family patterns, then the pack's passes, then the shape passes
//       (StructBits.cs, Typing.cs, Delegates.cs, ArrayStores.cs) and the compile gate (Gate.cs) with the gate list,
//       if one is given. Errors (stale or drifted rules, markers left in a repaired method, a bad stack, a pass that
//       failed) fail with exit code 1 and nothing written. Options:
//         --rules <prefix>        the rules whose names start with it; "*" is every rule, and "-" none
//         --rules-except <prefix> with --rules *: leave out the rules whose names start with it (repeatable)
//         --pass <class>          a pass of the pack's, run after the engine (repeatable, in order); see Pass below
//         --forbid <assembly>     the written assembly is read again and must name it nowhere (repeatable)
//         --forbid-native <prefix> and must have no P/Invoke into a native module starting with it (repeatable)
//   RecoveredRepairs pass <class> <in.dll> <out.dll> [--forbid ...] [--forbid-native ...]
//       One pass alone, with the same check (for a pack's tests).
//   RecoveredRepairs check <dll> [--forbid <assembly>]... [--forbid-native <prefix>]...
//       The same check on a file written elsewhere (build.py: a pack's replacement); deletes it on a failure.
//   RecoveredRepairs refs <dll> <assembly name> [<out.tsv>] [--native <prefix>]...
//       Where the assembly names the other one (AssemblyRefs.cs).
//   RecoveredRepairs bind <dll> <assembly name> <dir> [--search <dir>]...
//       Whether the dll's references into that assembly all resolve against the one in <dir> (Bind.cs).
//   RecoveredRepairs closure <dir> <assembly name>...
//       The named assemblies of the folder and what they reference, transitively (build.py --rewind-output).
//   RecoveredRepairs gaps <dll> <out.txt>
//       Every method with Rewind markers left: name, tab, marker count.
//   RecoveredRepairs gate <assembly name> <in.dll> <out.dll> <gate list>
//       The compile gate alone (for tests).
//
// A pass is a static class compiled in from the pack with
//     public static int Run(ModuleDefinition module, List<string> log, List<string> errors)
// that returns its site count, adds a line to log for each change and to errors for each failure. Any error fails the
// run, and nothing is written.
static class RecoveredRepairs
{
    // Positional arguments, and the --name value options (each may repeat).
    class Args
    {
        public readonly List<string> Positional = new List<string>();
        public readonly Dictionary<string, List<string>> Options = new Dictionary<string, List<string>>(StringComparer.Ordinal);
        public string Error;

        public Args(string[] args, params string[] known)
        {
            for (int i = 0; i < args.Length; i++)
            {
                if (!args[i].StartsWith("--")) { Positional.Add(args[i]); continue; }
                string name = args[i].Substring(2);
                if (!known.Contains(name)) { Error = "unknown option " + args[i]; return; }
                if (i + 1 >= args.Length) { Error = args[i] + " needs a value"; return; }
                List<string> values;
                if (!Options.TryGetValue(name, out values)) Options[name] = values = new List<string>();
                values.Add(args[++i]);
            }
        }

        public string[] All(string name)
        {
            List<string> values;
            return Options.TryGetValue(name, out values) ? values.ToArray() : new string[0];
        }
    }

    static Func<string, bool> RulesFor(Args a)
    {
        string[] rules = a.All("rules");
        string[] except = a.All("rules-except");
        string rule = rules.Length == 0 ? "*" : rules[0];
        if (rule == "-") return n => false;
        if (rule == "*") return n => !except.Any(p => n.StartsWith(p));
        return n => n.StartsWith(rule);
    }

    delegate int PassRun(ModuleDefinition module, List<string> log, List<string> errors);

    static PassRun FindPass(string name)
    {
        Type type = typeof(RecoveredRepairs).Assembly.GetType(name);
        if (type == null) return null;
        var run = type.GetMethod("Run", System.Reflection.BindingFlags.Static | System.Reflection.BindingFlags.Public |
                                        System.Reflection.BindingFlags.NonPublic,
                                 null, new[] { typeof(ModuleDefinition), typeof(List<string>), typeof(List<string>) }, null);
        if (run == null || run.ReturnType != typeof(int)) return null;
        return (PassRun)Delegate.CreateDelegate(typeof(PassRun), run);
    }

    // The pack's passes on the module, in order; false (with the errors printed) if one failed or doesn't exist.
    static bool Passes(ModuleDefinition module, string assembly, string[] passes, string[] forbid, string[] native)
    {
        if (passes.Length == 0) return true;
        foreach (string f in forbid)
            Console.WriteLine(assembly + ": before the passes, " + AssemblyRefs.Find(module, f, native, false).Summary(f));
        foreach (string name in passes)
        {
            PassRun run = FindPass(name);
            if (run == null)
            {
                Console.WriteLine("ERROR no pass " + name + " (a static class with `int Run(ModuleDefinition, List<string>, List<string>)`)");
                return false;
            }
            var lines = new List<string>();
            var errors = new List<string>();
            int sites = run(module, lines, errors);
            foreach (string l in lines) Console.WriteLine(l);
            foreach (string err in errors) Console.WriteLine("ERROR " + err);
            Console.WriteLine(assembly + ": pass " + name + ", " + sites + " sites");
            if (errors.Count > 0) return false;
        }
        return true;
    }

    // Writes the module, then validates the file written (Validate).
    static bool WriteChecked(ModuleDefinition module, string path, string[] forbid, string[] native)
    {
        module.Write(path);
        return Validate(path, forbid, native);
    }

    // The one check on every assembly the build writes, repaired (apply, pass) or compiled from a pack's replacement
    // (check): the file is read back, and nothing in it may name a forbidden assembly, its type and assembly reference
    // tables included (which in memory are still the input's), nor P/Invoke a native module starting with a forbidden
    // prefix. Each list is checked on its own, so a native prohibition holds with no forbidden assembly. On a failure
    // the file is deleted.
    static bool Validate(string path, string[] forbid, string[] native)
    {
        if (forbid.Length == 0 && native.Length == 0) return true;
        ModuleDefinition written = Read(path);
        bool ok = true;
        foreach (string f in forbid)
        {
            AssemblyRefs.Report left = AssemblyRefs.Find(written, f, new string[0]);
            Console.WriteLine("written: " + left.Summary(f));
            if (left.Total == 0) continue;
            foreach (string o in left.Other) Console.WriteLine("ERROR still names " + f + ": " + o);
            foreach (string m in left.Sites.Keys) Console.WriteLine("ERROR still names " + f + ": " + m);
            ok = false;
        }
        if (native.Length > 0)
        {
            SortedSet<string> pinvokes = AssemblyRefs.PInvokes(written, native);
            Console.WriteLine("written: " + pinvokes.Count + " P/Invokes into " + string.Join(", ", native.Select(n => n + "*")));
            foreach (string o in pinvokes) Console.WriteLine("ERROR still calls a forbidden native module: " + o);
            if (pinvokes.Count > 0) ok = false;
        }
        written = null;
        if (!ok) File.Delete(path);
        return ok;
    }

    static ModuleDefinition Read(string path)
    {
        var resolver = new DefaultAssemblyResolver();
        resolver.AddSearchDirectory(Path.GetDirectoryName(Path.GetFullPath(path)));
        var read = new ReaderParameters { AssemblyResolver = resolver, ReadingMode = ReadingMode.Immediate, InMemory = true };
        return ModuleDefinition.ReadModule(path, read);
    }

    const string Usage = "usage: RecoveredRepairs apply <assembly name> <in.dll> <out.dll> [<gate list>] [--rules <prefix>|*|-] " +
        "[--rules-except <prefix>] [--pass <class>] [--forbid <assembly>] [--forbid-native <prefix>] | pass <class> <in.dll> <out.dll> " +
        "[--forbid ...] [--forbid-native ...] | check <dll> [--forbid ...] [--forbid-native ...] | gaps <dll> <out.txt> | refs <dll> <assembly name> [<out.tsv>] [--native <prefix>] | " +
        "bind <dll> <assembly name> <dir> [--search <dir>]... | closure <dir> <assembly name>... | gate <assembly name> <in.dll> <out.dll> <gate list>";

    static int Main(string[] argv)
    {
        var a = new Args(argv, "rules", "rules-except", "pass", "forbid", "forbid-native", "native", "search");
        if (a.Error != null) { Console.WriteLine(a.Error); Console.WriteLine(Usage); return 2; }
        string[] args = a.Positional.ToArray();
        string[] forbid = a.All("forbid");
        string[] forbidNative = a.All("forbid-native");
        if (args.Length == 3 && args[0] == "gaps")
        {
            ModuleDefinition module = Read(args[1]);
            using (var w = new StreamWriter(args[2]))
                foreach (MethodDefinition m in module.GetTypes().SelectMany(t => t.Methods).Where(m => m.HasBody))
                {
                    int n = Markers.Find(m).Count;
                    if (n > 0) w.WriteLine(Engine.Name(m) + "\t" + n);
                }
            return 0;
        }
        if (args.Length >= 3 && args[0] == "closure")
        {
            // The named assemblies of the folder and every assembly they reference, transitively: one name per line,
            // "missing <name>" for a reference the folder doesn't hold. Only the folder's own <name>.dll files are read.
            string dir = Path.GetFullPath(args[1]);
            var seen = new SortedSet<string>(StringComparer.OrdinalIgnoreCase);
            var missing = new SortedSet<string>(StringComparer.OrdinalIgnoreCase);
            var pending = new Stack<string>(args.Skip(2));
            while (pending.Count > 0)
            {
                string name = pending.Pop();
                if (seen.Contains(name) || missing.Contains(name)) continue;
                string file = Path.Combine(dir, name + ".dll");
                if (name.IndexOfAny(Path.GetInvalidFileNameChars()) >= 0 || !File.Exists(file)) { missing.Add(name); continue; }
                seen.Add(name);
                foreach (AssemblyNameReference r in ModuleDefinition.ReadModule(file).AssemblyReferences) pending.Push(r.Name);
            }
            foreach (string n in seen) Console.WriteLine(n);
            foreach (string n in missing) Console.WriteLine("missing " + n);
            return 0;
        }
        if ((args.Length == 3 || args.Length == 4) && args[0] == "refs")
        {
            AssemblyRefs.Report r = AssemblyRefs.Find(Read(args[1]), args[2], a.All("native"));
            Console.WriteLine(r.Summary(args[2]));
            if (args.Length == 4) AssemblyRefs.Write(r, args[3]);
            return 0;
        }
        if (args.Length == 4 && args[0] == "bind") return Bind.Run(args[1], args[2], args[3], a.All("search"));
        if (args.Length == 2 && args[0] == "check")
        {
            if (forbid.Length == 0 && forbidNative.Length == 0) { Console.WriteLine("check: give --forbid or --forbid-native"); return 2; }
            return Validate(args[1], forbid, forbidNative) ? 0 : 1;
        }
        if (args.Length == 4 && args[0] == "pass")
        {
            ModuleDefinition module = Read(args[2]);
            if (!Passes(module, module.Assembly.Name.Name, new[] { args[1] }, forbid, forbidNative)) return 1;
            return WriteChecked(module, args[3], forbid, forbidNative) ? 0 : 1;
        }
        if (args.Length == 5 && args[0] == "gate")
        {
            ModuleDefinition module = Read(args[2]);
            var lines = new List<string>();
            var errors = new List<string>();
            int gated = Gate.Run(module, args[1], args[4], lines, errors);
            foreach (string l in lines) Console.WriteLine(l);
            foreach (string err in errors) Console.WriteLine("ERROR " + err);
            Console.WriteLine(args[1] + ": compile gate, " + gated + " methods");
            if (errors.Count > 0) return 1;
            module.Write(args[3]);
            return 0;
        }
        if ((args.Length == 4 || args.Length == 5) && args[0] == "apply")
        {
            ModuleDefinition module = Read(args[2]);
            var watch = System.Diagnostics.Stopwatch.StartNew();
            // RADICAL_REPAIRS_PIN=1: also take rules without hashes and print the hashes to paste in (the engine's pin mode).
            bool pin = Environment.GetEnvironmentVariable("RADICAL_REPAIRS_PIN") == "1";
            Engine engine = Engine.Run(module, pin ? Mode.Pin : Mode.Strict, RulesFor(a), true);
            foreach (string p in engine.Pins) Console.WriteLine("PIN " + p);
            foreach (string w in engine.Warnings) Console.WriteLine("WARNING " + w);
            foreach (string e in engine.Errors) Console.WriteLine("ERROR " + e);
            Console.WriteLine("patterns: " + engine.PatternsKept + " methods finished, " + engine.PatternsDropped + " tried and put back");
            if (engine.PatternReport != null)
                foreach (var f in engine.PatternReport.Kept)
                    Console.WriteLine("  " + f.Key + ": " + f.Value.Removed + " markers in " + f.Value.Methods + " finished methods");
            Console.WriteLine(args[1] + ": " + engine.RuleCount + " rules, " + engine.SiteCount + " sites, " + engine.Errors.Count + " errors, " + watch.ElapsedMilliseconds + " ms");
            if (engine.Errors.Count > 0 || (engine.Pins.Count > 0 && !pin)) return 1;
            // The pack's passes, after the engine (its rules' hashes see Rewind's IL) and before the shape passes
            // (which then don't meet the code a pass took out).
            if (!Passes(module, args[1], a.All("pass"), forbid, forbidNative)) return 1;
            // Shapes of Rewind's output, after the engine so its hashes see Rewind's IL.
            var lines = new List<string>();
            int structBits = StructBits.Run(module, lines);
            foreach (string l in lines) Console.WriteLine(l);
            Console.WriteLine(args[1] + ": struct-bits pattern, " + structBits + " sites");
            lines.Clear();
            int typeofs = Typing.TypeOfs(module, lines);
            Console.WriteLine(args[1] + ": typeof pattern, " + typeofs + " sites");
            int selfTypes = Typing.SelfGetTypes(module, lines);
            Console.WriteLine(args[1] + ": this.GetType() pattern, " + selfTypes + " sites");
            int narrowed = Typing.NarrowStores(module, lines);
            foreach (string l in lines) Console.WriteLine(l);
            Console.WriteLine(args[1] + ": narrow-store pattern, " + narrowed + " sites");
            lines.Clear();
            int delegates = Delegates.Run(module, lines);
            foreach (string l in lines) Console.WriteLine(l);
            Console.WriteLine(args[1] + ": inlined-delegate pattern, " + delegates + " sites");
            lines.Clear();
            int stores = ArrayStores.Run(module, lines);
            foreach (string l in lines) Console.WriteLine(l);
            Console.WriteLine(args[1] + ": struct-array-store pattern, " + stores + " sites");
            lines.Clear();
            var gateErrors = new List<string>();
            int gated = Gate.Run(module, args[1], args.Length == 5 ? args[4] : null, lines, gateErrors);
            foreach (string l in lines) Console.WriteLine(l);
            foreach (string err in gateErrors) Console.WriteLine("ERROR " + err);
            Console.WriteLine(args[1] + ": compile gate, " + gated + " methods");
            if (gateErrors.Count > 0) return 1;
            return WriteChecked(module, args[3], forbid, forbidNative) ? 0 : 1;
        }
        Console.WriteLine(Usage);
        return 2;
    }
}

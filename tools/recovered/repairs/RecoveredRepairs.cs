using System;
using System.IO;
using System.Linq;
using Mono.Cecil;
using Repairs;

// Radical's driver for the T2D port's repair engine (tools/downgrade/repairs in t2d-no-fate-vita, MIT),
// compiled by tools/recovered/build.py with the port's engine, the port's rules and this repo's rules
// (tools/recovered/rules). It runs the engine on Rewind's IL as Rewind wrote it and writes the result
// with no retargeting: Radical keeps Unity 6's engine and class libraries.
//
//   RecoveredRepairs apply <assembly name> <in.dll> <out.dll> [<gate list>]
//       The rules for that assembly, then the family patterns. A rule belongs to InControl if its name
//       starts with "InControl_", and to Assembly-CSharp otherwise (all of the port's rules). Errors (stale or drifted rules, markers left in a repaired method, a bad
//       stack) fail with exit code 1 and nothing written. For Assembly-CSharp, then the platform pass
//       (Platform.cs), which takes Steamworks out; the written assembly is read again and must name Steamworks
//       nowhere. Then the shape passes (StructBits.cs, Typing.cs, Delegates.cs, ArrayStores.cs) and the compile
//       gate (Gate.cs) with the gate list, if one is given.
//   RecoveredRepairs platform <in.dll> <out.dll>
//       The platform pass alone, with the same check (for tests).
//   RecoveredRepairs refs <dll> <assembly name> [<out.tsv>]
//       Where the assembly names the other one (SteamRefs.cs).
//   RecoveredRepairs bind <dll> <assembly name> <dir>
//       Whether the dll's references into that assembly all resolve against the one in <dir> (Bind.cs).
//   RecoveredRepairs closure <dir> <assembly name>...
//       The named assemblies of the folder and what they reference, transitively (build.py --rewind-output).
//   RecoveredRepairs gaps <dll> <out.txt>
//       Every method with Rewind markers left: name, tab, marker count.
static class RecoveredRepairs
{
    static Func<string, bool> RulesFor(string assembly)
    {
        if (assembly == "InControl") return n => n.StartsWith("InControl_");
        return n => !n.StartsWith("InControl_");
    }

    // The platform pass on the module; false (with the errors printed) if it failed.
    static bool PlatformPass(ModuleDefinition module, string assembly)
    {
        var lines = new System.Collections.Generic.List<string>();
        var errors = new System.Collections.Generic.List<string>();
        SteamRefs.Report before = SteamRefs.Find(module, Platform.Steam, false);
        int sites = Platform.Run(module, lines, errors);
        foreach (string l in lines) Console.WriteLine(l);
        foreach (string err in errors) Console.WriteLine("ERROR " + err);
        Console.WriteLine(assembly + ": platform pass, " + sites + " sites; before it, " + before.Summary(Platform.Steam));
        return errors.Count == 0;
    }

    // Writes the module, then reads it back: with the platform pass run, nothing in it may name Steamworks, including
    // its type and assembly reference tables (which in memory are still the input's).
    static bool WriteChecked(ModuleDefinition module, string path, bool platform)
    {
        module.Write(path);
        if (!platform) return true;
        SteamRefs.Report left = SteamRefs.Find(Read(path), Platform.Steam);
        Console.WriteLine("written: " + left.Summary(Platform.Steam));
        if (left.Total == 0) return true;
        foreach (string o in left.Other) Console.WriteLine("ERROR still names " + Platform.Steam + ": " + o);
        foreach (string m in left.Sites.Keys) Console.WriteLine("ERROR still names " + Platform.Steam + ": " + m);
        File.Delete(path);
        return false;
    }

    static ModuleDefinition Read(string path)
    {
        var resolver = new DefaultAssemblyResolver();
        resolver.AddSearchDirectory(Path.GetDirectoryName(Path.GetFullPath(path)));
        var read = new ReaderParameters { AssemblyResolver = resolver, ReadingMode = ReadingMode.Immediate, InMemory = true };
        return ModuleDefinition.ReadModule(path, read);
    }

    static int Main(string[] args)
    {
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
            var seen = new System.Collections.Generic.SortedSet<string>(StringComparer.OrdinalIgnoreCase);
            var missing = new System.Collections.Generic.SortedSet<string>(StringComparer.OrdinalIgnoreCase);
            var pending = new System.Collections.Generic.Stack<string>(args.Skip(2));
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
            SteamRefs.Report r = SteamRefs.Find(Read(args[1]), args[2]);
            Console.WriteLine(r.Summary(args[2]));
            if (args.Length == 4) SteamRefs.Write(r, args[3]);
            return 0;
        }
        if (args.Length == 4 && args[0] == "bind") return Bind.Run(args[1], args[2], args[3]);
        if (args.Length == 3 && args[0] == "platform")
        {
            ModuleDefinition module = Read(args[1]);
            if (!PlatformPass(module, module.Assembly.Name.Name)) return 1;
            return WriteChecked(module, args[2], true) ? 0 : 1;
        }
        // The compile gate alone, for tests: gate <assembly name> <in.dll> <out.dll> <gate list>.
        if (args.Length == 5 && args[0] == "gate")
        {
            ModuleDefinition module = Read(args[2]);
            var lines = new System.Collections.Generic.List<string>();
            var errors = new System.Collections.Generic.List<string>();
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
            // RADICAL_REPAIRS_PIN=1: also take rules without hashes and print the hashes to paste in (the port's --pin).
            bool pin = Environment.GetEnvironmentVariable("RADICAL_REPAIRS_PIN") == "1";
            Engine engine = Engine.Run(module, pin ? Mode.Pin : Mode.Strict, RulesFor(args[1]), true);
            foreach (string p in engine.Pins) Console.WriteLine("PIN " + p);
            foreach (string w in engine.Warnings) Console.WriteLine("WARNING " + w);
            foreach (string e in engine.Errors) Console.WriteLine("ERROR " + e);
            Console.WriteLine("patterns: " + engine.PatternsKept + " methods finished, " + engine.PatternsDropped + " tried and put back");
            if (engine.PatternReport != null)
                foreach (var f in engine.PatternReport.Kept)
                    Console.WriteLine("  " + f.Key + ": " + f.Value.Removed + " markers in " + f.Value.Methods + " finished methods");
            Console.WriteLine(args[1] + ": " + engine.RuleCount + " rules, " + engine.SiteCount + " sites, " + engine.Errors.Count + " errors, " + watch.ElapsedMilliseconds + " ms");
            if (engine.Errors.Count > 0 || (engine.Pins.Count > 0 && !pin)) return 1;
            // Steam out of the game's code, after the engine (its rules' hashes see Rewind's IL) and before the shape
            // passes (which then don't meet the stubbed Steam code).
            bool platform = args[1] == Platform.GameAssembly;
            if (platform && !PlatformPass(module, args[1])) return 1;
            // Shapes of Rewind's output that the port's 2018.2 pipeline never met (InControl and Steamworks
            // were replaced there), after the engine so its hashes see Rewind's IL.
            var lines = new System.Collections.Generic.List<string>();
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
            var gateErrors = new System.Collections.Generic.List<string>();
            int gated = Gate.Run(module, args[1], args.Length == 5 ? args[4] : null, lines, gateErrors);
            foreach (string l in lines) Console.WriteLine(l);
            foreach (string err in gateErrors) Console.WriteLine("ERROR " + err);
            Console.WriteLine(args[1] + ": compile gate, " + gated + " methods");
            if (gateErrors.Count > 0) return 1;
            return WriteChecked(module, args[3], platform) ? 0 : 1;
        }
        Console.WriteLine("usage: RecoveredRepairs apply <assembly name> <in.dll> <out.dll> [<gate list>] | platform <in.dll> <out.dll> | gaps <dll> <out.txt> | refs <dll> <assembly name> [<out.tsv>] | bind <dll> <assembly name> <dir> | closure <dir> <assembly name>...");
        return 2;
    }
}

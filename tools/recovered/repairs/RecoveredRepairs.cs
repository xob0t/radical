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
//       starts with "InControl_", to Steamworks if "Steamworks_", and to Assembly-CSharp otherwise (all
//       of the port's rules). Errors (stale or drifted rules, markers left in a repaired method, a bad
//       stack) fail with exit code 1 and nothing written. Then the struct-bits pattern (StructBits.cs) and
//       the compile gate (Gate.cs) with the gate list, if one is given.
//   RecoveredRepairs gaps <dll> <out.txt>
//       Every method with Rewind markers left: name, tab, marker count.
static class RecoveredRepairs
{
    static Func<string, bool> RulesFor(string assembly)
    {
        if (assembly == "InControl") return n => n.StartsWith("InControl_");
        if (assembly == "Steamworks") return n => n.StartsWith("Steamworks_");
        return n => !n.StartsWith("InControl_") && !n.StartsWith("Steamworks_");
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
            module.Write(args[3]);
            return 0;
        }
        Console.WriteLine("usage: RecoveredRepairs apply <assembly name> <in.dll> <out.dll> | gaps <dll> <out.txt>");
        return 2;
    }
}

using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;

// The compile gate. A method whose recovered IL IL2CPP turns into C++ that the compiler rejects (an int64
// stack slot handed on as an object, a struct shifted as an integer) can't be built at all. Such a method gets
// a body that throws, the way a Rewind marker does when reached:
//
//   throw new NotSupportedException("radical gate: <method>: its recovered IL does not compile")
//
// so the rest of the assembly builds, and a run shows whether the game ever reaches it.
//
// The list it is given (<work>/recovered/gate-work.txt, written by build.py) holds `assembly <tab> method`
// lines with the full managed name (Repairs' Namespace.Type::name(ParamTypes)). build.py writes a method there
// only after tools/recovered/cpp_errors.py resolved a C++ error to exactly that one method, and only if the
// game pack's gate list (docs/game-pack.md) names it. Here every line must match exactly one method of the assembly;
// none or several is an error and nothing is written. A gated method is a gap: build.py counts it.
static class Gate
{
    public static int Run(ModuleDefinition module, string assembly, string listPath, List<string> log, List<string> errors)
    {
        if (listPath == null || !File.Exists(listPath)) return 0;
        var wanted = new List<string>();
        foreach (string line in File.ReadAllLines(listPath))
        {
            string l = line.Split('#')[0].TrimEnd();
            if (l.Length == 0) continue;
            string[] f = l.Split('\t');
            if (f.Length != 2) { errors.Add("gate list line is not `assembly <tab> method`: " + line); continue; }
            if (f[0].Trim() == assembly) wanted.Add(f[1].Trim());
        }
        if (wanted.Count == 0) return 0;
        var byName = module.GetTypes().SelectMany(t => t.Methods).Where(x => x.HasBody).GroupBy(Repairs.Engine.Name).ToDictionary(g => g.Key, g => g.ToList());
        MethodReference ctor = module.ImportReference(typeof(NotSupportedException).GetConstructor(new[] { typeof(string) }));
        int n = 0;
        foreach (string name in wanted.Distinct())
        {
            List<MethodDefinition> hits;
            if (!byName.TryGetValue(name, out hits)) { errors.Add("gate: no method " + name + " in " + assembly); continue; }
            if (hits.Count != 1) { errors.Add("gate: " + hits.Count + " methods are named " + name + " in " + assembly); continue; }
            MethodDefinition m = hits[0];
            MethodBody body = m.Body;
            body.Instructions.Clear();
            body.ExceptionHandlers.Clear();
            body.Variables.Clear();
            body.InitLocals = false;
            ILProcessor il = body.GetILProcessor();
            il.Append(il.Create(OpCodes.Ldstr, "radical gate: " + name + ": its recovered IL does not compile"));
            il.Append(il.Create(OpCodes.Newobj, ctor));
            il.Append(il.Create(OpCodes.Throw));
            log.Add("GATED " + name);
            n++;
        }
        return n;
    }
}

using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;

// The compile gate. A method whose recovered IL IL2CPP turns into C++ that the compiler rejects (an int64
// stack slot handed on as an object, a struct shifted as an integer, a delegate stored into an IntPtr) can't
// be built at all. Such a method gets a body that throws, the way a Rewind marker does when reached:
//
//   throw new NotSupportedException("radical gate: <method>: its recovered IL does not compile")
//
// so the rest of the assembly builds, and a run shows whether the game ever reaches it. The list comes from
// the C++ compiler's errors (tools/recovered/cpp_errors.py maps them to IL2CPP's C++ method names,
// <Type>_<Method>); a line names the C++ file's assembly and that name. Every method of the assembly whose
// escaped type and method name give that name is gated, overloads included, and each is reported. A gated
// method is a gap: build.py counts it with the marker methods.
static class Gate
{
    // IL2CPP's C++ identifiers: every character that isn't a letter, digit or '_' becomes '_'.
    static string Escape(string s)
    {
        var c = s.ToCharArray();
        for (int i = 0; i < c.Length; i++)
            if (!(char.IsLetterOrDigit(c[i]) && c[i] < 128) && c[i] != '_') c[i] = '_';
        return new string(c);
    }

    static IEnumerable<string> CppNames(MethodDefinition m)
    {
        string method = Escape(m.Name);
        TypeDefinition t = m.DeclaringType;
        yield return Escape(t.Name) + "_" + method;
        // Nested types: IL2CPP may also prefix the declaring types.
        string outer = Escape(t.Name);
        for (TypeDefinition d = t.DeclaringType; d != null; d = d.DeclaringType)
        {
            outer = Escape(d.Name) + "_" + outer;
            yield return outer + "_" + method;
        }
    }

    public static int Run(ModuleDefinition module, string assembly, string listPath, List<string> log)
    {
        if (listPath == null || !File.Exists(listPath)) return 0;
        var wanted = new HashSet<string>();
        foreach (string line in File.ReadAllLines(listPath))
        {
            string[] f = line.Split('\t');
            if (f.Length < 2 || line.StartsWith("#")) continue;
            // Generic instances are compiled into Generics*.cpp; their definitions may be in any assembly.
            if (f[0] == assembly || f[0] == "Generics" || f[0] == "*") wanted.Add(f[1]);
        }
        if (wanted.Count == 0) return 0;
        TypeReference nse = module.ImportReference(typeof(NotSupportedException));
        MethodReference ctor = module.ImportReference(typeof(NotSupportedException).GetConstructor(new[] { typeof(string) }));
        int n = 0;
        foreach (MethodDefinition m in module.GetTypes().SelectMany(t => t.Methods).Where(x => x.HasBody).ToList())
        {
            if (!CppNames(m).Any(wanted.Contains)) continue;
            MethodBody body = m.Body;
            body.Instructions.Clear();
            body.ExceptionHandlers.Clear();
            body.Variables.Clear();
            body.InitLocals = false;
            ILProcessor il = body.GetILProcessor();
            il.Append(il.Create(OpCodes.Ldstr, "radical gate: " + Repairs.Engine.Name(m) + ": its recovered IL does not compile"));
            il.Append(il.Create(OpCodes.Newobj, ctor));
            il.Append(il.Create(OpCodes.Throw));
            log.Add("GATED " + Repairs.Engine.Name(m));
            n++;
        }
        return n;
    }
}

using System;
using System.Collections.Generic;
using System.Linq;
using System.Text.RegularExpressions;
using Mono.Cecil;
using Mono.Cecil.Cil;

// A shape of Rewind's output that names no game method: a struct stored into an array element through IL2CPP's
// ArraySetAt helper, with the struct copied from the native stack frame. Rewind builds the struct into a local
// and then loses the store:
//
//   newobj S::.ctor(...); stloc Vs; __Rewind.Effect("__ArraySetAt(t0, <i>L, __frame())")
//
// where t0 is the array, the only local of type S[] in the method (stored by its newarr). The repair is the
// element store the helper made: `ldloc Varr; ldc.i4 <i>; ldloc Vs; stelem S`. Any other ArraySetAt marker
// (another index expression, no S[] local or more than one) is left.
static class ArrayStores
{
    static readonly Regex Text = new Regex(@"^__ArraySetAt\(t\d+, (\d+)L, __frame\(\)\)$");

    static VariableDefinition StoredLocal(MethodDefinition m, Instruction i)
    {
        switch (i.OpCode.Code)
        {
            case Code.Stloc_0: return m.Body.Variables[0];
            case Code.Stloc_1: return m.Body.Variables[1];
            case Code.Stloc_2: return m.Body.Variables[2];
            case Code.Stloc_3: return m.Body.Variables[3];
            case Code.Stloc: case Code.Stloc_S: return (VariableDefinition)i.Operand;
        }
        return null;
    }

    public static int Run(ModuleDefinition module, List<string> log)
    {
        int n = 0;
        foreach (MethodDefinition m in module.GetTypes().SelectMany(t => t.Methods).Where(x => x.HasBody))
        {
            bool changed = false;
            foreach (Repairs.Marker k in Repairs.Markers.Find(m))
            {
                Match match = Text.Match(k.Text);
                if (!match.Success || k.IsValue) continue;
                VariableDefinition value = k.Ldstr.Previous == null ? null : StoredLocal(m, k.Ldstr.Previous);
                string where = Repairs.Engine.Name(m) + " IL_" + k.Ldstr.Offset.ToString("x4");
                if (value == null || !value.VariableType.IsValueType) { log.Add("ARRAY STORE REFUSED " + where + ": no struct stored right before"); continue; }
                var arrays = m.Body.Variables.Where(v => v.VariableType is ArrayType && ((ArrayType)v.VariableType).ElementType.FullName == value.VariableType.FullName).ToList();
                if (arrays.Count != 1) { log.Add("ARRAY STORE REFUSED " + where + ": " + arrays.Count + " locals of type " + value.VariableType.Name + "[]"); continue; }
                if (!changed) Repairs.Cleanup.LongBranches(m.Body);
                ILProcessor il = m.Body.GetILProcessor();
                // The marker's ldstr becomes the array's load (branches to it stay valid); its call the rest.
                k.Ldstr.OpCode = OpCodes.Ldloc;
                k.Ldstr.Operand = arrays[0];
                il.InsertAfter(k.Ldstr, il.Create(OpCodes.Ldc_I4, int.Parse(match.Groups[1].Value)));
                il.InsertBefore(k.Call, il.Create(OpCodes.Ldloc, value));
                k.Call.OpCode = OpCodes.Stelem_Any;
                k.Call.Operand = module.ImportReference(value.VariableType);
                n++;
                changed = true;
            }
            if (changed) log.Add("ARRAY STORES " + Repairs.Engine.Name(m));
        }
        return n;
    }
}

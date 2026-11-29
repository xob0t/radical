using System;
using System.Collections.Generic;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;

// A shape of Rewind's output that names no game method (Rewind issue 24's, which the port meets in
// Game.start): a local typed as a class derived from the type of the value stored into it. Rewind types the
// local by what the native code did with the value (a devirtualized call, a class test it saw), but the IL
// value is the base type, so IL2CPP's C++ assigns a `StringComparer_t*` to an `OrdinalCaseSensitiveComparer_t*`
// and the compiler rejects it. The repair puts back the cast the native code needed none of:
//
//   <value of type S> stloc V (V : T, T derived from S)   ->   <value> castclass T stloc V
//
// A castclass that fails at run time is a Rewind error made loud, not a new one. Only a value whose type the
// instruction right before the store gives (a call's return, a field, a local, an argument) is taken.
static class Typing
{
    static TypeReference Pushed(MethodDefinition m, Instruction i)
    {
        switch (i.OpCode.Code)
        {
            case Code.Call: case Code.Callvirt: return ((MethodReference)i.Operand).ReturnType;
            case Code.Ldfld: case Code.Ldsfld: return ((FieldReference)i.Operand).FieldType;
            case Code.Ldloc: case Code.Ldloc_S: return ((VariableDefinition)i.Operand).VariableType;
            case Code.Ldloc_0: return m.Body.Variables[0].VariableType;
            case Code.Ldloc_1: return m.Body.Variables[1].VariableType;
            case Code.Ldloc_2: return m.Body.Variables[2].VariableType;
            case Code.Ldloc_3: return m.Body.Variables[3].VariableType;
        }
        return null;
    }

    static VariableDefinition Stored(MethodDefinition m, Instruction i)
    {
        switch (i.OpCode.Code)
        {
            case Code.Stloc: case Code.Stloc_S: return (VariableDefinition)i.Operand;
            case Code.Stloc_0: return m.Body.Variables[0];
            case Code.Stloc_1: return m.Body.Variables[1];
            case Code.Stloc_2: return m.Body.Variables[2];
            case Code.Stloc_3: return m.Body.Variables[3];
        }
        return null;
    }

    // True if derived (a class) has baseType among its base classes, base excluded.
    static bool DerivesFrom(TypeReference derived, TypeReference baseType)
    {
        if (derived.IsGenericParameter || baseType.IsGenericParameter || derived.IsValueType || baseType.IsValueType) return false;
        if (derived.FullName == baseType.FullName) return false;
        TypeDefinition d = derived.Resolve();
        for (int guard = 0; d != null && d.BaseType != null && guard < 32; guard++)
        {
            if (d.BaseType.FullName == baseType.FullName) return true;
            d = d.BaseType.Resolve();
        }
        return false;
    }

    // Another shape: `typeof(T)` inlined. IL2CPP's Type.GetTypeFromHandle tests the handle and reads the Type
    // object the runtime keeps for it; Rewind keeps the test on the handle (ldtoken T, get_Value() != 0) and writes
    // the read as `__address(__reference_arithmetic((Enum.InternalBoxEnum(typeof(T), 1L) + 32L)))` followed by
    // GetType(). The repair: `ldtoken T; call Type::GetTypeFromHandle` in place of the marker and the GetType call,
    // with T the token the test loads just before (its name must be the marker's).
    static readonly System.Text.RegularExpressions.Regex TypeOfText = new System.Text.RegularExpressions.Regex(
        @"^__address\(__reference_arithmetic\(\(Enum\.InternalBoxEnum\(typeof\(([\w`]+)\), .*\) \+ 32L\)\)\)$");

    public static int TypeOfs(ModuleDefinition module, List<string> log)
    {
        int n = 0;
        MethodReference fromHandle = null;
        foreach (MethodDefinition m in module.GetTypes().SelectMany(t => t.Methods).Where(x => x.HasBody))
        {
            foreach (Repairs.Marker k in Repairs.Markers.Find(m))
            {
                var match = TypeOfText.Match(k.Text);
                if (!match.Success || !k.IsValue) continue;
                Instruction next = k.Call.Next;
                if (next == null || !(next.Operand is MethodReference) || ((MethodReference)next.Operand).FullName != "System.Type System.Object::GetType()") continue;
                TypeReference token = null;
                Instruction p = k.Ldstr.Previous;
                for (int i = 0; p != null && i < 12; i++, p = p.Previous)
                    if (p.OpCode.Code == Code.Ldtoken) { token = p.Operand as TypeReference; break; }
                string where = Repairs.Engine.Name(m) + " IL_" + k.Ldstr.Offset.ToString("x4");
                if (token == null || token.Name != match.Groups[1].Value) { log.Add("TYPEOF REFUSED " + where + ": no ldtoken " + match.Groups[1].Value + " before it"); continue; }
                if (fromHandle == null)
                    fromHandle = module.ImportReference(typeof(Type).GetMethod("GetTypeFromHandle"));
                k.Ldstr.OpCode = OpCodes.Ldtoken;
                k.Ldstr.Operand = token;
                k.Call.Operand = fromHandle;
                next.OpCode = OpCodes.Nop;
                next.Operand = null;
                log.Add("TYPEOF " + where + " typeof(" + token.FullName + ")");
                n++;
            }
        }
        return n;
    }

    // And `this.GetType()` in an instance method, inlined to a read of the object's class: Rewind writes
    //   __Rewind.Opaque<Int64>("__undefined()"); ldftn <the method itself>; conv.i4; callvirt RuntimeFieldInfo::GetParentType(Boolean)
    // (the class read taken for a virtual call). The repair is `ldarg.0; callvirt Object::GetType()`. Only that
    // exact run, with the method's own ldftn, is taken.
    public static int SelfGetTypes(ModuleDefinition module, List<string> log)
    {
        int n = 0;
        MethodReference getType = null;
        foreach (MethodDefinition m in module.GetTypes().SelectMany(t => t.Methods).Where(x => x.HasBody && x.HasThis))
        {
            foreach (Repairs.Marker k in Repairs.Markers.Find(m))
            {
                if (!k.IsValue || k.Text != "__undefined()") continue;
                Instruction a = k.Call.Next, b = a == null ? null : a.Next, c = b == null ? null : b.Next;
                if (c == null || a.OpCode.Code != Code.Ldftn || ((MethodReference)a.Operand).FullName != m.FullName) continue;
                if (b.OpCode.Code != Code.Conv_I4 || c.OpCode.Code != Code.Callvirt || !c.Operand.ToString().Contains("RuntimeFieldInfo::GetParentType")) continue;
                if (getType == null) getType = module.ImportReference(typeof(object).GetMethod("GetType"));
                k.Ldstr.OpCode = OpCodes.Ldarg_0; k.Ldstr.Operand = null;
                k.Call.OpCode = OpCodes.Callvirt; k.Call.Operand = getType;
                foreach (Instruction x in new[] { a, b, c }) { x.OpCode = OpCodes.Nop; x.Operand = null; }
                log.Add("SELF GETTYPE " + Repairs.Engine.Name(m) + " IL_" + k.Ldstr.Offset.ToString("x4"));
                n++;
            }
        }
        return n;
    }

    public static int NarrowStores(ModuleDefinition module, List<string> log)
    {
        int n = 0;
        foreach (MethodDefinition m in module.GetTypes().SelectMany(t => t.Methods).Where(x => x.HasBody))
        {
            var ins = m.Body.Instructions;
            for (int k = 1; k < ins.Count; k++)
            {
                VariableDefinition v = Stored(m, ins[k]);
                if (v == null) continue;
                TypeReference s = Pushed(m, ins[k - 1]);
                // From System.Object IL2CPP writes a C cast itself, and the C++ compiles: left as it is.
                if (s == null || s.FullName == "System.Object" || !DerivesFrom(v.VariableType, s)) continue;
                Repairs.Cleanup.LongBranches(m.Body);  // the insertion moves code; keep every branch in reach
                ILProcessor il = m.Body.GetILProcessor();
                il.InsertBefore(ins[k], il.Create(OpCodes.Castclass, module.ImportReference(v.VariableType)));
                log.Add("NARROW STORE " + Repairs.Engine.Name(m) + " IL_" + ins[k - 1].Offset.ToString("x4") + " " + s.FullName + " -> V" + v.Index + " " + v.VariableType.FullName);
                n++;
                k++;
            }
        }
        return n;
    }
}

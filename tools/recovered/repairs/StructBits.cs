using System;
using System.Collections.Generic;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;

// A shape of Rewind's output that names no game method: an 8-byte struct of two 4-byte fields (Vector2,
// XInputDotNetPure's StickValue) that the native code kept in one 64-bit register, recovered as integer
// arithmetic on the struct value itself. MSVC reads the first field as the register's low half and the second
// as its high half (`shr rax, 32`); Rewind writes
//
//   <struct value> conv.i4                       the first field's bits
//   <struct value> ldc.i4 32 shr.un conv.i4      the second field's bits
//
// and then reinterprets the int32 through a local (`stloc Vn; ldloca Vn; ldobj Single`). IL2CPP refuses the
// shift ("Cannot get stack type for Vector2"), and a conv of a struct is meaningless. The repair reads the
// bits from the struct's address, which is what the native code's register held:
//
//   <struct address> ldind.i4                    the first field's bits
//   <struct address> ldc.i4.4 add ldind.i4       the second field's bits
//
// where the address is the operand of the `ldobj` (`ldarg.0` of a struct's own method, or any address
// pushed right before it), or `ldarga`/`ldloca` for a struct argument or local loaded by value. Only these
// shapes are taken; any other use of a struct value as an integer is left and reported, for a rule.
static class StructBits
{
    static bool IsTwoFloatStruct(TypeReference t)
    {
        if (t == null || !t.IsValueType || t.IsPrimitive) return false;
        TypeDefinition d = t.Resolve();
        if (d == null || d.IsEnum) return false;
        var fields = d.Fields.Where(f => !f.IsStatic).ToList();
        if (fields.Count == 1) return IsTwoFloatStruct(fields[0].FieldType);
        return fields.Count == 2 && fields.All(f => f.FieldType.MetadataType == MetadataType.Single || f.FieldType.MetadataType == MetadataType.Int32);
    }

    static TypeReference StructPushed(MethodDefinition m, Instruction i)
    {
        switch (i.OpCode.Code)
        {
            case Code.Ldobj: return (TypeReference)i.Operand;
            case Code.Call: case Code.Callvirt: return ((MethodReference)i.Operand).ReturnType;
            case Code.Ldarg_0: case Code.Ldarg_1: case Code.Ldarg_2: case Code.Ldarg_3: case Code.Ldarg_S: case Code.Ldarg:
            {
                ParameterDefinition p = Arg(m, i);
                return p == null ? null : p.ParameterType;
            }
            case Code.Ldloc_0: case Code.Ldloc_1: case Code.Ldloc_2: case Code.Ldloc_3: case Code.Ldloc_S: case Code.Ldloc:
                return Local(m, i).VariableType;
        }
        return null;
    }

    static ParameterDefinition Arg(MethodDefinition m, Instruction i)
    {
        int n;
        switch (i.OpCode.Code)
        {
            case Code.Ldarg_0: n = 0; break;
            case Code.Ldarg_1: n = 1; break;
            case Code.Ldarg_2: n = 2; break;
            case Code.Ldarg_3: n = 3; break;
            default: return (ParameterDefinition)i.Operand;
        }
        if (m.HasThis) { if (n == 0) return null; n--; }
        return m.Parameters[n];
    }

    static VariableDefinition Local(MethodDefinition m, Instruction i)
    {
        switch (i.OpCode.Code)
        {
            case Code.Ldloc_0: return m.Body.Variables[0];
            case Code.Ldloc_1: return m.Body.Variables[1];
            case Code.Ldloc_2: return m.Body.Variables[2];
            case Code.Ldloc_3: return m.Body.Variables[3];
            default: return (VariableDefinition)i.Operand;
        }
    }

    // Replaces the struct load with its address: ldobj goes (its address operand is already pushed);
    // ldarg/ldloc become ldarga/ldloca.
    // A call's result goes to a new local first, and its address is pushed.
    static void ToAddress(MethodDefinition m, ILProcessor il, Instruction load, TypeReference type)
    {
        if (load.OpCode.Code == Code.Ldobj) { load.OpCode = OpCodes.Nop; load.Operand = null; return; }
        if (load.OpCode.Code == Code.Call || load.OpCode.Code == Code.Callvirt)
        {
            var temp = new VariableDefinition(type);
            m.Body.Variables.Add(temp);
            Instruction store = il.Create(OpCodes.Stloc, temp);
            il.InsertAfter(load, store);
            il.InsertAfter(store, il.Create(OpCodes.Ldloca, temp));
            return;
        }
        if (load.OpCode.Name.StartsWith("ldarg")) { ParameterDefinition p = Arg(m, load); load.OpCode = OpCodes.Ldarga; load.Operand = p; return; }
        VariableDefinition v = Local(m, load);
        load.OpCode = OpCodes.Ldloca; load.Operand = v;
    }

    // Returns the number of sites repaired; adds a line per site and per refusal to log.
    public static int Run(ModuleDefinition module, List<string> log)
    {
        int sites = 0;
        foreach (MethodDefinition m in module.GetTypes().SelectMany(t => t.Methods).Where(x => x.HasBody))
        {
            var ins = m.Body.Instructions;
            bool changed = false;
            for (int k = 0; k + 1 < ins.Count; k++)
            {
                Instruction load = ins[k];
                TypeReference t = StructPushed(m, load);
                if (t == null || !t.IsValueType || t.IsPrimitive) continue;
                TypeDefinition td = t.Resolve();
                if (td == null || td.IsEnum) continue;
                Instruction next = ins[k + 1];
                bool low = next.OpCode.Code == Code.Conv_I4 || next.OpCode.Code == Code.Conv_U4;
                bool high = k + 3 < ins.Count && next.OpCode.Code == Code.Ldc_I4_S && Convert.ToInt32(next.Operand) == 32 &&
                            ins[k + 2].OpCode.Code == Code.Shr_Un && (ins[k + 3].OpCode.Code == Code.Conv_I4 || ins[k + 3].OpCode.Code == Code.Conv_U4);
                bool arith = low || high || next.OpCode.Code == Code.Shr_Un || next.OpCode.Code == Code.Shr || next.OpCode.Code.ToString().StartsWith("Conv_");
                if (!arith) continue;
                string where = Repairs.Engine.Name(m) + " IL_" + load.Offset.ToString("x4") + " " + t.FullName;
                if (!(low || high) || !IsTwoFloatStruct(t))
                {
                    if (next.OpCode.Code == Code.Ldc_I4_S || next.OpCode.Code.ToString().StartsWith("Conv_"))
                        log.Add("STRUCT BITS REFUSED " + where + " (" + next.OpCode.Name + ")");
                    continue;
                }
                if (!changed) Repairs.Cleanup.LongBranches(m.Body);  // the edits change sizes; keep every branch in reach
                ILProcessor il = m.Body.GetILProcessor();
                ToAddress(m, il, load, t);
                if (load.OpCode.Code == Code.Call || load.OpCode.Code == Code.Callvirt) k += 2;
                if (low)
                {
                    next.OpCode = OpCodes.Ldind_I4; next.Operand = null;
                }
                else
                {
                    next.OpCode = OpCodes.Ldc_I4_4; next.Operand = null;
                    ins[k + 2].OpCode = OpCodes.Add;
                    ins[k + 3].OpCode = OpCodes.Ldind_I4;
                }
                log.Add("STRUCT BITS " + where + (low ? " first field" : " second field"));
                sites++;
                changed = true;
            }
        }
        return sites;
    }
}

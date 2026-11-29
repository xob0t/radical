using System;
using System.Collections.Generic;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;

// A shape of Rewind's output that names no game method: a delegate made with `new D(target, method)`, which
// IL2CPP inlined (il2cpp_codegen_delegate's object allocation, then its fields one by one). Rewind writes
//
//   ldtoken D; call Type::GetTypeFromHandle; call FormatterServices::GetUninitializedObject; castclass D; stloc Vd
//   ldloc Vd; <__methodcode() marker>; stfld Delegate::method_ptr
//   ldloc Vd; ldftn M; stfld Delegate::method
//   ldloc Vd; <target>; stfld Delegate::m_target
//   ... method_code, the static/virtual tests on the method's flags (__undefined() markers), invoke_impl ...
//   ldloc Vd; ldc.i8 <address>; conv.i; stfld Delegate::extra_arg
//
// which IL2CPP's C++ rejects (an int64 into a pointer field) and which, compiled, would write the native
// addresses of this build into the delegate. The repair is what the native code was compiled from:
//
//   <target>; ldftn M; newobj D::.ctor(Object, IntPtr); stloc Vd
//
// over the whole run from the ldtoken to the extra_arg store. Only a run that nothing outside branches into, and
// that holds exactly one ldftn and one m_target store, is taken; the code only the run branched to (IL2CPP's
// throw when the method's flags don't fit) is then unreachable and goes.
static class Delegates
{
    static bool IsDelegate(TypeReference t)
    {
        TypeDefinition d = t.Resolve();
        for (int guard = 0; d != null && d.BaseType != null && guard < 8; guard++)
        {
            if (d.BaseType.FullName == "System.MulticastDelegate") return true;
            d = d.BaseType.Resolve();
        }
        return false;
    }

    static VariableDefinition StoredLocal(MethodDefinition m, Instruction i)
    {
        switch (i.OpCode.Code)
        {
            case Code.Stloc_0: return m.Body.Variables[0];
            case Code.Stloc_1: return m.Body.Variables[1];
            case Code.Stloc_2: return m.Body.Variables[2];
            case Code.Stloc_3: return m.Body.Variables[3];
            default: return (VariableDefinition)i.Operand;
        }
    }

    static bool Is(Instruction i, Code code, string operandPart)
    {
        return i.OpCode.Code == code && i.Operand != null && i.Operand.ToString().Contains(operandPart);
    }

    static MethodReference Ctor(ModuleDefinition module, TypeReference delegateType)
    {
        TypeDefinition d = delegateType.Resolve();
        MethodDefinition ctor = d.Methods.Single(m => m.IsConstructor && !m.IsStatic && m.Parameters.Count == 2);
        if (!(delegateType is GenericInstanceType)) return module.ImportReference(ctor);
        MethodReference open = module.ImportReference(ctor);
        var r = new MethodReference(".ctor", open.ReturnType, module.ImportReference(delegateType)) { HasThis = true };
        foreach (ParameterDefinition p in open.Parameters) r.Parameters.Add(new ParameterDefinition(p.ParameterType));
        return r;
    }

    public static int Run(ModuleDefinition module, List<string> log)
    {
        int sites = 0;
        foreach (MethodDefinition m in module.GetTypes().SelectMany(t => t.Methods).Where(x => x.HasBody).ToList())
        {
            bool changed = false;
            for (int k = 2; k + 2 < m.Body.Instructions.Count; k++)
            {
                var ins = m.Body.Instructions;
                if (!Is(ins[k], Code.Call, "FormatterServices::GetUninitializedObject")) continue;
                if (!Is(ins[k - 1], Code.Call, "System.Type::GetTypeFromHandle") || ins[k - 2].OpCode.Code != Code.Ldtoken) continue;
                var type = ins[k - 2].Operand as TypeReference;
                if (type == null || ins[k + 1].OpCode.Code != Code.Castclass || !IsDelegate(type)) continue;
                string where = Repairs.Engine.Name(m) + " IL_" + ins[k - 2].Offset.ToString("x4") + " " + type.FullName;
                Instruction store = ins[k + 2];
                if (!store.OpCode.Name.StartsWith("stloc")) { log.Add("DELEGATE REFUSED " + where + ": not stored to a local"); continue; }
                int start = k - 2, end = -1;
                for (int j = k + 3; j < ins.Count && j < k + 80; j++)
                    if (Is(ins[j], Code.Stfld, "System.Delegate::extra_arg")) { end = j; break; }
                if (end < 0) { log.Add("DELEGATE REFUSED " + where + ": no extra_arg store"); continue; }
                var run = new HashSet<Instruction>(ins.Skip(start).Take(end - start + 1));
                var ftns = run.Where(i => i.OpCode.Code == Code.Ldftn).ToList();
                var targets = run.Where(i => Is(i, Code.Stfld, "System.Delegate::m_target")).ToList();
                if (ftns.Count != 1 || targets.Count != 1) { log.Add("DELEGATE REFUSED " + where + ": " + ftns.Count + " ldftn, " + targets.Count + " m_target stores"); continue; }
                Instruction targetLoad = targets[0].Previous;
                if (!(targetLoad.OpCode.Code == Code.Ldnull || targetLoad.OpCode.Name.StartsWith("ldarg") || targetLoad.OpCode.Name.StartsWith("ldloc")))
                { log.Add("DELEGATE REFUSED " + where + ": target is " + targetLoad.OpCode.Name); continue; }
                bool entered = ins.Where(i => !run.Contains(i)).Any(i =>
                    (i.Operand is Instruction && run.Contains((Instruction)i.Operand) && (Instruction)i.Operand != ins[start]) ||
                    (i.Operand is Instruction[] && ((Instruction[])i.Operand).Any(t => run.Contains(t) && t != ins[start])));
                bool handlers = m.Body.ExceptionHandlers.Any(h => new[] { h.TryStart, h.TryEnd, h.HandlerStart, h.HandlerEnd, h.FilterStart }
                    .Any(b => b != null && run.Contains(b) && b != ins[start]));
                if (entered || handlers) { log.Add("DELEGATE REFUSED " + where + ": code outside the run branches into it"); continue; }
                if (!changed) Repairs.Cleanup.LongBranches(m.Body);
                ILProcessor il = m.Body.GetILProcessor();
                Instruction first = ins[start];
                // The first instruction stays (branches to the run land on it), changed into the target's load.
                Instruction target = Instruction.Create(OpCodes.Nop);
                target.OpCode = targetLoad.OpCode;
                target.Operand = targetLoad.Operand;
                var replacement = new[] { il.Create(OpCodes.Ldftn, (MethodReference)ftns[0].Operand), il.Create(OpCodes.Newobj, Ctor(module, type)),
                                          il.Create(OpCodes.Stloc, StoredLocal(m, store)) };
                for (int j = end; j > start; j--) ins.RemoveAt(j);
                first.OpCode = target.OpCode;
                first.Operand = target.Operand;
                Instruction after = first;
                foreach (Instruction r in replacement) { il.InsertAfter(after, r); after = r; }
                log.Add("DELEGATE " + where + " -> new " + type.Name + "(" + targetLoad.OpCode.Name + ", " + ((MethodReference)ftns[0].Operand).Name + ")");
                sites++;
                changed = true;
            }
            if (changed)
                foreach (string marker in Repairs.Cleanup.RemoveUnreachable(m))
                    log.Add("DELEGATE unreachable marker removed in " + Repairs.Engine.Name(m) + ": " + marker);
        }
        return sites;
    }
}

using System;
using System.Collections.Generic;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;

// What a pack's platform pass does to take a dropped library out of a game assembly (a store SDK, analytics, a crash
// reporter), so that each port doesn't carry its own copy: stub methods so they return their result type's default,
// replace calls into the library with the default of what they return, prune declarations that name it and nothing
// uses, then check that nothing names it any more and drop the assembly reference. Taken from the platform passes of
// xob0t/t2d-radical and xob0t/rubinite-radical (both MIT).
//
// A pass calls these from its Run(ModuleDefinition, List<string> log, List<string> errors) (docs/game-pack.md,
// "Passes"). Each adds a line to log for each change, prefixed with the pass's tag, and adds to errors for each thing
// it can't do; each returns its site count. The usual order:
//
//   var changed = new HashSet<MethodDefinition>();
//   n += PlatformStubs.StubType(module, "SteamManager", "PLATFORM", changed, log, errors);
//   n += PlatformStubs.StubMethod(module, "System.Boolean Saves::IsOnSteamDeck()", "PLATFORM", changed, log, errors);
//   n += PlatformStubs.StubCallsInto(module, "Steamworks", "PLATFORM", changed, log, errors);
//   PlatformStubs.CheckStacks(changed, "PLATFORM", errors);
//   if (errors.Count > 0) return n;
//   n += PlatformStubs.Prune(module, "Steamworks", "PLATFORM", log, errors);
//   n += PlatformStubs.Drop(module, new[] { "Steamworks" }, new[] { "steam_api" }, "PLATFORM", log, errors);
//
// Drop is the last step: it removes the assembly reference only when nothing in the module names the assembly, since a
// type reference whose scope is gone would be written wrong. The driver reads the written file back and checks it
// again against the pack's forbid and forbid_native (RecoveredRepairs check).
static class PlatformStubs
{
    // Replaces the method's body with one that zeroes its out parameters and returns its result type's default.
    // Returns null, or why it can't (an instance constructor, which must still call its base, or a by-ref return).
    public static string Stub(MethodDefinition method)
    {
        if (method.IsConstructor && !method.IsStatic) return "it is a constructor";
        if (!method.HasBody) return "it has no body";
        TypeReference returns = method.ReturnType;
        if (returns.IsByReference) return "it returns by reference";
        method.Body = new MethodBody(method) { InitLocals = true };
        ILProcessor il = method.Body.GetILProcessor();
        foreach (ParameterDefinition parameter in method.Parameters)
        {
            if (!parameter.IsOut || !(parameter.ParameterType is ByReferenceType)) continue;
            il.Emit(OpCodes.Ldarg, parameter);
            il.Emit(OpCodes.Initobj, ((ByReferenceType)parameter.ParameterType).ElementType);
        }
        foreach (Instruction i in Default(method.Body, returns)) il.Append(i);
        il.Emit(OpCodes.Ret);
        return null;
    }

    // Stubs every method with a body in the type named (Cecil's full name, "Ns.Outer/Inner" for a nested type), but its
    // constructors, and with nested, in its nested types too. A type that isn't there is an error.
    public static int StubType(ModuleDefinition module, string typeName, string tag, ISet<MethodDefinition> changed,
                               List<string> log, List<string> errors, bool nested = true)
    {
        TypeDefinition type = module.GetType(typeName);
        if (type == null) { errors.Add(tag + " stub " + typeName + ": NO MATCH (no type)"); return 0; }
        IEnumerable<TypeDefinition> types = nested ? AssemblyRefs.AllTypes(new[] { type }) : new[] { type };
        MethodDefinition[] methods = types.SelectMany(t => t.Methods).Where(m => m.HasBody && !m.IsConstructor).ToArray();
        if (methods.Length == 0) { errors.Add(tag + " stub " + typeName + ": NO MATCH (no method with a body)"); return 0; }
        int n = 0;
        foreach (MethodDefinition method in methods) n += StubOne(method, tag, changed, log, errors);
        return n;
    }

    // Stubs the one method whose Cecil FullName is fullName ("System.Boolean Ns.Type::Name(System.String)"). No match,
    // or a constructor, is an error that lists the methods of that name.
    public static int StubMethod(ModuleDefinition module, string fullName, string tag, ISet<MethodDefinition> changed,
                                 List<string> log, List<string> errors)
    {
        int colons = fullName.IndexOf("::", StringComparison.Ordinal);
        int space = fullName.LastIndexOf(' ', colons < 0 ? 0 : colons);
        int paren = fullName.IndexOf('(');
        if (colons < 0 || space < 0 || paren < colons)
        {
            errors.Add(tag + " stub " + fullName + ": not a method's full name (\"<return> <type>::<name>(<parameters>)\")");
            return 0;
        }
        string typeName = fullName.Substring(space + 1, colons - space - 1);
        string name = fullName.Substring(colons + 2, paren - colons - 2);
        TypeDefinition type = module.GetType(typeName);
        if (type == null) { errors.Add(tag + " stub " + fullName + ": NO MATCH (no type " + typeName + ")"); return 0; }
        MethodDefinition[] found = type.Methods.Where(m => m.FullName == fullName).ToArray();
        if (found.Length != 1)
        {
            errors.Add(tag + " stub " + fullName + ": NO MATCH; " + typeName + " has " +
                       string.Join(", ", type.Methods.Where(m => m.Name == name).Select(m => m.FullName).DefaultIfEmpty("no " + name)));
            return 0;
        }
        return StubOne(found[0], tag, changed, log, errors);
    }

    static int StubOne(MethodDefinition method, string tag, ISet<MethodDefinition> changed, List<string> log, List<string> errors)
    {
        string why = Stub(method);
        if (why != null) { errors.Add(tag + " stub " + Repairs.Engine.Name(method) + ": " + why); return 0; }
        if (changed != null) changed.Add(method);
        log.Add(tag + " stub " + Repairs.Engine.Name(method));
        return 1;
    }

    // In every method with a body, each call or callvirt to a method that names the assembly (AssemblyRefs.Names: its
    // declaring type, signature or generic arguments) becomes pops of its arguments (and this) and the default of what
    // it returns. A call that passes a by-ref argument the callee would write, or that returns by reference, is an
    // error: the default isn't what the code after it reads. Other instructions that name the assembly (newobj, a field
    // access, ldtoken, a cast) are left for the pass to handle; Drop reports any that remain.
    public static int StubCallsInto(ModuleDefinition module, string assembly, string tag, ISet<MethodDefinition> changed,
                                    List<string> log, List<string> errors)
    {
        int n = 0;
        foreach (TypeDefinition type in AssemblyRefs.AllTypes(module.Types))
            foreach (MethodDefinition method in type.Methods.Where(m => m.HasBody))
                n += StubCallsInto(method, assembly, tag, changed, log, errors);
        return n;
    }

    public static int StubCallsInto(MethodDefinition method, string assembly, string tag, ISet<MethodDefinition> changed,
                                    List<string> log, List<string> errors)
    {
        int n = 0;
        MethodBody body = method.Body;
        foreach (Instruction call in body.Instructions.ToArray())
        {
            if (call.OpCode.Code != Code.Call && call.OpCode.Code != Code.Callvirt) continue;
            var callee = call.Operand as MethodReference;
            if (callee == null || !AssemblyRefs.Names(callee, assembly)) continue;
            if (call.Previous != null && (call.Previous.OpCode.Code == Code.Constrained || call.Previous.OpCode.Code == Code.Tail))
            {
                errors.Add(tag + " call " + Repairs.Engine.Name(method) + " -> " + callee.FullName + ": has a prefix");
                continue;
            }
            if (callee.ReturnType.IsByReference || callee.Parameters.Any(p => p.ParameterType.IsByReference))
            {
                errors.Add(tag + " call " + Repairs.Engine.Name(method) + " -> " + callee.FullName + ": passes or returns by reference");
                continue;
            }
            // Cecil 0.10 writes a short branch's operand as given, so code inserted before its target could overflow it.
            if (n == 0) Repairs.Cleanup.LongBranches(body);
            ReplaceCall(body, call, callee);
            if (changed != null) changed.Add(method);
            log.Add(tag + " call " + Repairs.Engine.Name(method) + " -> " + callee.FullName + " = default");
            n++;
        }
        return n;
    }

    // The call instruction itself becomes the first pop (or a nop), so a branch to it still lands at the right place.
    static void ReplaceCall(MethodBody body, Instruction call, MethodReference callee)
    {
        int pops = callee.Parameters.Count + (callee.HasThis ? 1 : 0);
        ILProcessor il = body.GetILProcessor();
        Instruction last = call;
        call.OpCode = pops > 0 ? OpCodes.Pop : OpCodes.Nop;
        call.Operand = null;
        for (int i = 1; i < pops; i++)
        {
            Instruction pop = il.Create(OpCodes.Pop);
            il.InsertAfter(last, pop);
            last = pop;
        }
        if (callee.ReturnType.MetadataType == MetadataType.Void) return;
        TypeReference returns = Resolved(callee.ReturnType, callee);
        foreach (Instruction i in Default(body, returns))
        {
            il.InsertAfter(last, i);
            last = i;
        }
    }

    // A generic parameter of the callee's declaring type or of the callee, as the call site instantiates it.
    static TypeReference Resolved(TypeReference type, MethodReference callee)
    {
        var parameter = type as GenericParameter;
        if (parameter == null) return type;
        var method = callee as GenericInstanceMethod;
        if (parameter.Type == GenericParameterType.Method && method != null && parameter.Position < method.GenericArguments.Count)
            return method.GenericArguments[parameter.Position];
        var declaring = callee.DeclaringType as GenericInstanceType;
        if (parameter.Type == GenericParameterType.Type && declaring != null && parameter.Position < declaring.GenericArguments.Count)
            return declaring.GenericArguments[parameter.Position];
        return type;
    }

    // Instructions that push the type's default: 0 of the right width for primitives, null for a reference, and a
    // zeroed local for any other value type or a generic parameter.
    public static List<Instruction> Default(MethodBody body, TypeReference type)
    {
        var o = new List<Instruction>();
        switch (type.MetadataType)
        {
            case MetadataType.Void:
                return o;
            case MetadataType.Boolean: case MetadataType.Char: case MetadataType.SByte: case MetadataType.Byte:
            case MetadataType.Int16: case MetadataType.UInt16: case MetadataType.Int32: case MetadataType.UInt32:
                o.Add(Instruction.Create(OpCodes.Ldc_I4_0));
                return o;
            case MetadataType.Int64: case MetadataType.UInt64:
                o.Add(Instruction.Create(OpCodes.Ldc_I4_0));
                o.Add(Instruction.Create(OpCodes.Conv_I8));
                return o;
            case MetadataType.Single:
                o.Add(Instruction.Create(OpCodes.Ldc_R4, 0f));
                return o;
            case MetadataType.Double:
                o.Add(Instruction.Create(OpCodes.Ldc_R8, 0.0));
                return o;
            case MetadataType.IntPtr: case MetadataType.UIntPtr:
                o.Add(Instruction.Create(OpCodes.Ldc_I4_0));
                o.Add(Instruction.Create(OpCodes.Conv_I));
                return o;
            case MetadataType.Pointer: case MetadataType.FunctionPointer:
                o.Add(Instruction.Create(OpCodes.Ldc_I4_0));
                o.Add(Instruction.Create(OpCodes.Conv_U));
                return o;
        }
        if (type.IsValueType || type.IsGenericParameter)
        {
            body.InitLocals = true;
            var local = new VariableDefinition(type);
            body.Variables.Add(local);
            o.Add(Instruction.Create(OpCodes.Ldloca, local));
            o.Add(Instruction.Create(OpCodes.Initobj, type));
            o.Add(Instruction.Create(OpCodes.Ldloc, local));
        }
        else o.Add(Instruction.Create(OpCodes.Ldnull));
        return o;
    }

    // The engine's stack check (Repairs.StackCheck) on every changed method: depths agree where paths meet, no
    // underflow, ret right.
    public static void CheckStacks(IEnumerable<MethodDefinition> changed, string tag, List<string> errors)
    {
        foreach (MethodDefinition method in changed)
        {
            string bad = Repairs.StackCheck.Check(method);
            if (bad != null) errors.Add(tag + ": " + Repairs.Engine.Name(method) + ": " + bad);
        }
    }

    // After the stubs: removes what names the assembly and nothing uses. A field whose type names it, a method whose
    // signature names it (not virtual, not a constructor), and a property or event whose type names it (with its
    // accessors, when nothing calls them); every custom attribute that names it; and an unused local whose type names
    // it becomes object (removing it would renumber the others). Something that names it and is still used is an
    // error: the pass must stub its users first.
    public static int Prune(ModuleDefinition module, string assembly, string tag, List<string> log, List<string> errors)
    {
        var usedFields = new HashSet<FieldDefinition>();
        var usedMethods = new HashSet<MethodDefinition>();
        foreach (TypeDefinition type in AssemblyRefs.AllTypes(module.Types))
            foreach (MethodDefinition method in type.Methods.Where(m => m.HasBody))
                foreach (Instruction instruction in method.Body.Instructions)
                {
                    var f = instruction.Operand as FieldReference;
                    if (f != null) { FieldDefinition d = Resolve(f); if (d != null) usedFields.Add(d); }
                    var m = instruction.Operand as MethodReference;
                    if (m != null) { MethodDefinition d = Resolve(m is GenericInstanceMethod ? ((GenericInstanceMethod)m).ElementMethod : m); if (d != null) usedMethods.Add(d); }
                }
        int n = 0;
        foreach (KeyValuePair<string, ICustomAttributeProvider> provider in AssemblyRefs.Providers(module).ToArray())
        {
            if (!provider.Value.HasCustomAttributes) continue;
            foreach (CustomAttribute a in provider.Value.CustomAttributes.ToArray())
            {
                if (!AssemblyRefs.Names(a, assembly)) continue;
                provider.Value.CustomAttributes.Remove(a);
                log.Add(tag + " prune attribute [" + a.AttributeType.FullName + "] on " + provider.Key);
                n++;
            }
        }
        foreach (TypeDefinition type in AssemblyRefs.AllTypes(module.Types).ToArray())
        {
            foreach (PropertyDefinition property in type.Properties.ToArray())
            {
                if (!AssemblyRefs.Names(property.PropertyType, assembly)) continue;
                MethodDefinition[] accessors = new[] { property.GetMethod, property.SetMethod }.Where(m => m != null).ToArray();
                if (accessors.Any(m => usedMethods.Contains(m) || m.IsVirtual))
                {
                    errors.Add(tag + " prune: property " + type.FullName + "::" + property.Name + " names " + assembly + " and is still used or virtual");
                    continue;
                }
                type.Properties.Remove(property);
                foreach (MethodDefinition m in accessors) type.Methods.Remove(m);
                log.Add(tag + " prune property " + type.FullName + "::" + property.Name);
                n++;
            }
            foreach (EventDefinition e in type.Events.ToArray())
            {
                if (!AssemblyRefs.Names(e.EventType, assembly)) continue;
                MethodDefinition[] accessors = new[] { e.AddMethod, e.RemoveMethod, e.InvokeMethod }.Where(m => m != null).ToArray();
                if (accessors.Any(m => usedMethods.Contains(m) || m.IsVirtual))
                {
                    errors.Add(tag + " prune: event " + type.FullName + "::" + e.Name + " names " + assembly + " and is still used or virtual");
                    continue;
                }
                type.Events.Remove(e);
                foreach (MethodDefinition m in accessors) type.Methods.Remove(m);
                log.Add(tag + " prune event " + type.FullName + "::" + e.Name);
                n++;
            }
            foreach (FieldDefinition field in type.Fields.ToArray())
            {
                if (!AssemblyRefs.Names(field.FieldType, assembly)) continue;
                if (usedFields.Contains(field))
                {
                    errors.Add(tag + " prune: field " + type.FullName + "::" + field.Name + " names " + assembly + " and is still used");
                    continue;
                }
                type.Fields.Remove(field);
                log.Add(tag + " prune field " + type.FullName + "::" + field.Name + " : " + field.FieldType.FullName);
                n++;
            }
            foreach (MethodDefinition method in type.Methods.ToArray())
            {
                if (AssemblyRefs.Names(method.ReturnType, assembly) || method.Parameters.Any(p => AssemblyRefs.Names(p.ParameterType, assembly)))
                {
                    if (usedMethods.Contains(method) || method.IsVirtual || method.IsConstructor)
                    {
                        errors.Add(tag + " prune: method " + Repairs.Engine.Name(method) + " names " + assembly +
                                   " in its signature and is still used, virtual or a constructor");
                        continue;
                    }
                    log.Add(tag + " prune method " + Repairs.Engine.Name(method));  // before Remove clears DeclaringType
                    type.Methods.Remove(method);
                    n++;
                    continue;
                }
                if (!method.HasBody) continue;
                var usedLocals = new HashSet<VariableDefinition>();
                foreach (Instruction i in method.Body.Instructions)
                {
                    VariableDefinition v = Local(method.Body, i);
                    if (v != null) usedLocals.Add(v);
                }
                foreach (VariableDefinition v in method.Body.Variables)
                {
                    if (!AssemblyRefs.Names(v.VariableType, assembly)) continue;
                    if (usedLocals.Contains(v))
                    {
                        errors.Add(tag + " prune: local V" + v.Index + " of " + Repairs.Engine.Name(method) + " names " + assembly + " and is still used");
                        continue;
                    }
                    v.VariableType = module.TypeSystem.Object;
                    log.Add(tag + " prune local V" + v.Index + " of " + Repairs.Engine.Name(method));
                    n++;
                }
            }
        }
        return n;
    }

    // The local an ldloc/stloc/ldloca names, in either its short, long or macro form.
    static VariableDefinition Local(MethodBody body, Instruction i)
    {
        var v = i.Operand as VariableDefinition;
        if (v != null) return v;
        switch (i.OpCode.Code)
        {
            case Code.Ldloc_0: case Code.Stloc_0: return body.Variables.Count > 0 ? body.Variables[0] : null;
            case Code.Ldloc_1: case Code.Stloc_1: return body.Variables.Count > 1 ? body.Variables[1] : null;
            case Code.Ldloc_2: case Code.Stloc_2: return body.Variables.Count > 2 ? body.Variables[2] : null;
            case Code.Ldloc_3: case Code.Stloc_3: return body.Variables.Count > 3 ? body.Variables[3] : null;
        }
        return null;
    }

    static FieldDefinition Resolve(FieldReference f)
    {
        try { return f.Resolve(); } catch (AssemblyResolutionException) { return null; }
    }

    static MethodDefinition Resolve(MethodReference m)
    {
        try { return m.Resolve(); } catch (AssemblyResolutionException) { return null; }
    }

    // The last step: for each assembly, nothing in the module may name it (AssemblyRefs.Find, without the module's
    // type reference table, which in memory is still the file's) and no method may P/Invoke a native module starting
    // with one of the prefixes. If so, the assembly references and the native module references go; otherwise each
    // thing left is an error, and nothing is removed. Returns the references removed.
    public static int Drop(ModuleDefinition module, string[] assemblies, string[] native, string tag,
                           List<string> log, List<string> errors)
    {
        int before = errors.Count;
        foreach (string assembly in assemblies)
        {
            AssemblyRefs.Report left = AssemblyRefs.Find(module, assembly, false);
            foreach (KeyValuePair<string, int> kv in left.Sites.OrderBy(k => k.Key, StringComparer.Ordinal))
                errors.Add(tag + ": still names " + assembly + ": " + kv.Key + " in " + string.Join(" ", left.Users[kv.Key]));
            foreach (string o in left.Other) errors.Add(tag + ": still names " + assembly + ": " + o);
        }
        foreach (string o in AssemblyRefs.PInvokes(module, native)) errors.Add(tag + ": still calls a dropped native module: " + o);
        if (errors.Count > before) return 0;
        int n = 0;
        foreach (string assembly in assemblies)
            foreach (AssemblyNameReference r in module.AssemblyReferences.Where(a => string.Equals(a.Name, assembly, StringComparison.OrdinalIgnoreCase)).ToArray())
            {
                module.AssemblyReferences.Remove(r);
                log.Add(tag + " assembly reference " + r.FullName + " removed");
                n++;
            }
        foreach (ModuleReference r in module.ModuleReferences.Where(m => native.Any(p => m.Name.StartsWith(p, StringComparison.OrdinalIgnoreCase))).ToArray())
        {
            module.ModuleReferences.Remove(r);
            log.Add(tag + " module reference " + r.Name + " removed");
            n++;
        }
        return n;
    }
}

using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;

// Whether one assembly's references into another bind: every type reference scoped to the other assembly, and every
// member reference (field, method, generic method instance) whose declaring type is one of its types, must resolve,
// by Cecil's rules (name, then the full signature, then the base types). For InControl's replacement
// (tools/recovered/incontrol), which stands in for the recovered InControl under the same assembly and type names:
// Assembly-CSharp's references were made against the shipped InControl and are bound to the replacement unchanged.
//
//   RecoveredRepairs bind <dll> <assembly name> <dir of that assembly>
//
// prints "<assembly>: T types, M members referenced; U unresolved", then "UNRESOLVED <reference>" for each one and
// exits 1 if there is any. A virtual method the replacement doesn't declare as overridable is reported too
// (Assembly-CSharp's PlayerActions overrides nothing, so this holds trivially today).
static class Bind
{
    public static int Run(string dll, string assembly, string dir)
    {
        // The named assembly comes from <dir> only (the dll's own folder may hold another one of that name); the
        // rest from the dll's folder.
        var resolver = new PinnedResolver(assembly, Path.Combine(Path.GetFullPath(dir), assembly + ".dll"));
        resolver.AddSearchDirectory(Path.GetDirectoryName(Path.GetFullPath(dll)));
        var read = new ReaderParameters { AssemblyResolver = resolver, ReadingMode = ReadingMode.Immediate, InMemory = true };
        ModuleDefinition module = ModuleDefinition.ReadModule(dll, read);
        Console.WriteLine(assembly + ": bound to " + resolver.Pinned.MainModule.FileName);
        var unresolved = new SortedSet<string>(StringComparer.Ordinal);
        int types = 0, members = 0;
        foreach (TypeReference t in module.GetTypeReferences())
        {
            if (!Scoped(t, assembly)) continue;
            types++;
            if (t.Resolve() == null) unresolved.Add("type " + t.FullName);
        }
        foreach (MemberReference m in module.GetMemberReferences())
        {
            TypeReference owner = m.DeclaringType;
            if (owner == null) continue;
            var spec = owner as GenericInstanceType;
            if (!Scoped(spec != null ? spec.ElementType : owner, assembly)) continue;
            members++;
            IMemberDefinition def = null;
            var field = m as FieldReference;
            var method = m as MethodReference;
            if (field != null) def = field.Resolve();
            else if (method != null) def = method.Resolve();
            if (def == null) unresolved.Add((field != null ? "field " : "method ") + m.FullName);
        }
        // Instructions, for generic method instances (GetMemberReferences lists their element methods only).
        foreach (MethodDefinition md in module.GetTypes().SelectMany(t => t.Methods).Where(x => x.HasBody))
            foreach (Instruction i in md.Body.Instructions)
            {
                var gm = i.Operand as GenericInstanceMethod;
                if (gm == null || !Scoped(gm.DeclaringType, assembly)) continue;
                if (gm.Resolve() == null) unresolved.Add("method " + gm.FullName + " (in " + md.FullName + ")");
            }
        // A game type deriving from one of the assembly's types: what it overrides must be virtual there.
        foreach (TypeDefinition t in module.GetTypes())
        {
            if (t.BaseType == null || !Scoped(t.BaseType, assembly)) continue;
            TypeDefinition baseDef = t.BaseType.Resolve();
            if (baseDef == null) continue;
            foreach (MethodDefinition md in t.Methods.Where(x => x.IsVirtual && x.IsReuseSlot))
            {
                MethodDefinition over = FindVirtual(baseDef, md);
                if (over == null) unresolved.Add("override " + md.FullName + " (no virtual " + md.Name + " in " + baseDef.FullName + ")");
            }
        }
        Console.WriteLine(assembly + ": " + types + " types, " + members + " members referenced; " + unresolved.Count + " unresolved");
        foreach (string u in unresolved) Console.WriteLine("UNRESOLVED " + u);
        return unresolved.Count == 0 ? 0 : 1;
    }

    static MethodDefinition FindVirtual(TypeDefinition type, MethodDefinition md)
    {
        for (TypeDefinition t = type; t != null; t = t.BaseType == null ? null : t.BaseType.Resolve())
            foreach (MethodDefinition m in t.Methods)
                if (m.IsVirtual && m.Name == md.Name && m.Parameters.Count == md.Parameters.Count &&
                    m.ReturnType.FullName == md.ReturnType.FullName &&
                    m.Parameters.Select(p => p.ParameterType.FullName).SequenceEqual(md.Parameters.Select(p => p.ParameterType.FullName)))
                    return m;
        return null;
    }

    static bool Scoped(TypeReference type, string assembly)
    {
        if (type == null) return false;
        while (type is TypeSpecification) type = ((TypeSpecification)type).ElementType;
        if (type.IsGenericParameter) return false;
        while (type.DeclaringType != null) type = type.DeclaringType;
        var scope = type.Scope as AssemblyNameReference;
        return scope != null && scope.Name == assembly;
    }

    sealed class PinnedResolver : DefaultAssemblyResolver
    {
        readonly string name;
        public readonly AssemblyDefinition Pinned;

        public PinnedResolver(string name, string file)
        {
            this.name = name;
            Pinned = AssemblyDefinition.ReadAssembly(file, new ReaderParameters { AssemblyResolver = this, InMemory = true });
        }

        public override AssemblyDefinition Resolve(AssemblyNameReference reference)
        {
            if (reference.Name == name) return Pinned;
            return base.Resolve(reference);
        }
    }
}

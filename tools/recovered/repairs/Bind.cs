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
// exits 1 if there is any. Cecil resolves by name and signature only, so a resolved member is also checked the way the
// runtime would use it:
// - a method's HasThis, ExplicitThis and calling convention must be the reference's (an instance call bound to a static
//   method, or the other way round, fails);
// - a field used by ldfld/stfld/ldflda must be an instance field, and by ldsfld/stsfld/ldsflda a static one;
// - a type, field or method must be accessible from the game: public, or family (protected) for a game type deriving
//   from its declaring type; nested types public all the way out;
// - a game type may not derive from a sealed type, and what it overrides must be a virtual, non-final, accessible
//   method there (Assembly-CSharp's PlayerActions overrides nothing, so this holds trivially today).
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
            else if (method != null)
            {
                var md = (MethodDefinition)def;
                if (md.HasThis != method.HasThis || md.ExplicitThis != method.ExplicitThis || md.CallingConvention != method.CallingConvention)
                    unresolved.Add("method " + m.FullName + " (the reference is " + Convention(method) + ", the definition " + Convention(md) + ")");
            }
        }
        // Each use in the game's code: static or instance by the opcode, and accessible from the using type.
        foreach (MethodDefinition user in module.GetTypes().SelectMany(t => t.Methods).Where(x => x.HasBody))
            foreach (Instruction i in user.Body.Instructions)
            {
                var fr = i.Operand as FieldReference;
                var mr = i.Operand as MethodReference;
                TypeReference owner = fr != null ? fr.DeclaringType : mr != null ? mr.DeclaringType : null;
                if (owner == null) continue;
                var spec = owner as GenericInstanceType;
                if (!Scoped(spec != null ? spec.ElementType : owner, assembly)) continue;
                string where = " (in " + user.FullName + ")";
                if (fr != null)
                {
                    FieldDefinition fd = fr.Resolve();
                    if (fd == null) continue;  // reported above
                    bool staticOp = i.OpCode.Code == Code.Ldsfld || i.OpCode.Code == Code.Stsfld || i.OpCode.Code == Code.Ldsflda;
                    bool instanceOp = i.OpCode.Code == Code.Ldfld || i.OpCode.Code == Code.Stfld || i.OpCode.Code == Code.Ldflda;
                    if ((staticOp && !fd.IsStatic) || (instanceOp && fd.IsStatic))
                        unresolved.Add("field " + fr.FullName + ": " + i.OpCode.Name + " on " + (fd.IsStatic ? "a static" : "an instance") + " field" + where);
                    if (!Accessible(fd.DeclaringType, user.DeclaringType) || !MemberAccessible(fd.IsPublic, fd.IsFamily || fd.IsFamilyOrAssembly, fd.DeclaringType, user.DeclaringType))
                        unresolved.Add("field " + fr.FullName + ": not accessible" + where);
                }
                else
                {
                    MethodDefinition md = mr.Resolve();
                    if (md == null) continue;
                    if (!Accessible(md.DeclaringType, user.DeclaringType) || !MemberAccessible(md.IsPublic, md.IsFamily || md.IsFamilyOrAssembly, md.DeclaringType, user.DeclaringType))
                        unresolved.Add("method " + mr.FullName + ": not accessible" + where);
                    if (i.OpCode.Code == Code.Newobj && (md.IsStatic || !md.IsConstructor))
                        unresolved.Add("method " + mr.FullName + ": newobj on a method that isn't an instance constructor" + where);
                }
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
            if (baseDef.IsSealed) unresolved.Add("type " + t.FullName + " derives from the sealed " + baseDef.FullName);
            if (!Accessible(baseDef, t)) unresolved.Add("type " + t.FullName + " derives from the inaccessible " + baseDef.FullName);
            foreach (MethodDefinition md in t.Methods.Where(x => x.IsVirtual && x.IsReuseSlot))
            {
                MethodDefinition over = FindVirtual(baseDef, md);
                if (over == null) unresolved.Add("override " + md.FullName + " (no virtual " + md.Name + " in " + baseDef.FullName + ")");
                else if (over.IsFinal) unresolved.Add("override " + md.FullName + " (" + over.FullName + " is final)");
                else if (!(over.IsPublic || over.IsFamily || over.IsFamilyOrAssembly))
                    unresolved.Add("override " + md.FullName + " (" + over.FullName + " isn't accessible)");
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

    static string Convention(MethodReference m)
    {
        return (m.HasThis ? "instance" : "static") + (m.ExplicitThis ? " explicit-this" : "") + " " + m.CallingConvention;
    }

    // The type, and every type it is nested in, is visible from another assembly.
    static bool Accessible(TypeDefinition type, TypeDefinition from)
    {
        for (TypeDefinition t = type; t != null; t = t.DeclaringType)
        {
            if (t.IsPublic || t.IsNestedPublic) continue;
            if ((t.IsNestedFamily || t.IsNestedFamilyOrAssembly) && Derives(from, t.DeclaringType)) continue;
            return false;
        }
        return true;
    }

    // A member seen from another assembly: public, or protected (family, or family-or-assembly) from a type deriving
    // from its declaring type.
    static bool MemberAccessible(bool isPublic, bool isFamily, TypeDefinition declaring, TypeDefinition from)
    {
        return isPublic || (isFamily && Derives(from, declaring));
    }

    static bool Derives(TypeDefinition type, TypeDefinition ancestor)
    {
        for (TypeDefinition t = type; t != null; t = t.BaseType == null ? null : t.BaseType.Resolve())
            if (t == ancestor || t.FullName == ancestor.FullName && t.Module.Assembly.Name.Name == ancestor.Module.Assembly.Name.Name) return true;
        // a nested type sees its outer types' protected members too
        return type != null && type.DeclaringType != null && Derives(type.DeclaringType, ancestor);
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

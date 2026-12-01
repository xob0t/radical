using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;

// Whether one assembly's references into another bind: every type reference scoped to the other assembly, and every
// member reference (field, method, generic method instance) whose declaring type is one of its types, must resolve,
// by Cecil's rules (name, then the full signature, then the base types). For a game pack's replacement assembly
// (docs/game-pack.md), which stands in for a recovered one under the same assembly and type names: the game's
// references were made against the shipped assembly and are bound to the replacement unchanged.
//
//   RecoveredRepairs bind <dll> <assembly name> <dir of that assembly>
//
// prints "<assembly>: T types, M members referenced; U unresolved", then "UNRESOLVED <reference>" for each one and
// exits 1 if there is any. Cecil resolves by name and signature only, so a resolved member is also checked the way the
// runtime would use it:
// - a method's HasThis, ExplicitThis and calling convention must be the reference's (an instance call bound to a static
//   method, or the other way round, fails);
// - a field used by ldfld/stfld/ldflda must be an instance field, and by ldsfld/stsfld/ldsflda a static one;
// - a type, field or method must be accessible from the game: public, family (protected) for a game type deriving
//   from its declaring type, or internal when the assembly grants InternalsVisibleTo to the game; nested types
//   accessible all the way out;
// - a game type may not derive from a sealed type, and what it overrides must be a virtual, non-final, accessible
//   method there;
// - a game type implementing one of the assembly's interfaces must implement an accessible interface, its explicit
//   overrides into the assembly must resolve to virtual non-final methods, and every concrete type must implement
//   every abstract instance method of every interface from the assembly it implements (directly, through a base
//   class, or through a base interface). Default interface methods with bodies are not required to be re-implemented.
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
                    if (!Accessible(fd.DeclaringType, user.DeclaringType) ||
                        !MemberAccessible(fd.IsPublic, fd.IsFamily || fd.IsFamilyOrAssembly,
                                          fd.IsAssembly || fd.IsFamilyOrAssembly, fd.IsFamilyAndAssembly,
                                          fd.DeclaringType, user.DeclaringType))
                        unresolved.Add("field " + fr.FullName + ": not accessible" + where);
                }
                else
                {
                    MethodDefinition md = mr.Resolve();
                    if (md == null) continue;
                    if (!Accessible(md.DeclaringType, user.DeclaringType) ||
                        !MemberAccessible(md.IsPublic, md.IsFamily || md.IsFamilyOrAssembly,
                                          md.IsAssembly || md.IsFamilyOrAssembly, md.IsFamilyAndAssembly,
                                          md.DeclaringType, user.DeclaringType))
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
        // A game type deriving from one of the assembly's types, or implementing one of its interfaces.
        foreach (TypeDefinition t in module.GetTypes())
        {
            if (t.BaseType != null && Scoped(t.BaseType, assembly))
            {
                TypeDefinition baseDef = t.BaseType.Resolve();
                if (baseDef != null)
                {
                    if (baseDef.IsSealed) unresolved.Add("type " + t.FullName + " derives from the sealed " + baseDef.FullName);
                    if (!Accessible(baseDef, t)) unresolved.Add("type " + t.FullName + " derives from the inaccessible " + baseDef.FullName);
                    foreach (MethodDefinition md in t.Methods.Where(x => x.IsVirtual && x.IsReuseSlot))
                    {
                        MethodDefinition over = FindVirtual(t.BaseType, md);
                        if (over == null) unresolved.Add("override " + md.FullName + " (no virtual " + md.Name + " in " + baseDef.FullName + ")");
                        else if (over.IsFinal) unresolved.Add("override " + md.FullName + " (" + over.FullName + " is final)");
                        else if (!MemberAccessible(over.IsPublic, over.IsFamily || over.IsFamilyOrAssembly,
                                                   over.IsAssembly || over.IsFamilyOrAssembly, over.IsFamilyAndAssembly,
                                                   over.DeclaringType, t))
                            unresolved.Add("override " + md.FullName + " (" + over.FullName + " isn't accessible)");
                    }
                }
            }
            // Explicit overrides (interface implementations or base overrides) targeting the assembly.
            foreach (MethodDefinition md in t.Methods)
                foreach (MethodReference ov in md.Overrides)
                {
                    if (ov.DeclaringType == null || !Scoped(ov.DeclaringType, assembly)) continue;
                    MethodDefinition odef = ov.Resolve();
                    if (odef == null) unresolved.Add("override " + md.FullName + " -> " + ov.FullName);
                    else if (!odef.IsVirtual) unresolved.Add("override " + md.FullName + " (" + odef.FullName + " is not virtual)");
                    else if (odef.IsFinal) unresolved.Add("override " + md.FullName + " (" + odef.FullName + " is final)");
                }
            // Direct interface implementations targeting the assembly: must be an accessible interface.
            foreach (InterfaceImplementation impl in t.Interfaces)
            {
                if (!Scoped(impl.InterfaceType, assembly)) continue;
                TypeDefinition ifaceDef = impl.InterfaceType.Resolve();
                if (ifaceDef == null) continue;  // reported above by GetTypeReferences
                if (!ifaceDef.IsInterface)
                {
                    unresolved.Add("type " + t.FullName + " implements non-interface " + ifaceDef.FullName);
                    continue;
                }
                if (!Accessible(ifaceDef, t))
                    unresolved.Add("type " + t.FullName + " implements inaccessible interface " + ifaceDef.FullName);
            }
            // Concrete types must implement every abstract instance method of every interface from the assembly they
            // implement directly, through a base class (including abstract bases), or through a base interface.
            if (!t.IsInterface && !t.IsAbstract)
            {
                var visited = new HashSet<string>(StringComparer.Ordinal);
                TypeDefinition cur = t;
                TypeReference[] curArgs = null;
                while (cur != null)
                {
                    foreach (InterfaceImplementation impl in cur.Interfaces)
                    {
                        TypeReference ifaceRef = SubstituteType(impl.InterfaceType, curArgs);
                        CheckInheritedInterfaces(t, ifaceRef, assembly, visited, unresolved);
                    }
                    if (cur.BaseType == null) break;
                    TypeReference nextRef = cur.BaseType;
                    curArgs = TypeArgsOf(nextRef, curArgs);
                    cur = nextRef.Resolve();
                }
            }
        }
        Console.WriteLine(assembly + ": " + types + " types, " + members + " members referenced; " + unresolved.Count + " unresolved");
        foreach (string u in unresolved) Console.WriteLine("UNRESOLVED " + u);
        return unresolved.Count == 0 ? 0 : 1;
    }

    static void CheckInheritedInterfaces(TypeDefinition implType, TypeReference ifaceRef, string assembly,
                                         HashSet<string> visited, SortedSet<string> unresolved)
    {
        string key = TypeKey(ifaceRef, null);
        if (!visited.Add(key)) return;
        TypeDefinition ifaceDef = ifaceRef.Resolve();
        if (ifaceDef == null || !ifaceDef.IsInterface) return;
        TypeReference[] ifaceArgs = TypeArgsOf(ifaceRef, null);
        bool inTarget = ifaceDef.Module != null && ifaceDef.Module.Assembly != null &&
            string.Equals(ifaceDef.Module.Assembly.Name.Name, assembly, StringComparison.OrdinalIgnoreCase);
        if (inTarget)
        {
            string display = TypeDisplay(ifaceRef, null);
            foreach (MethodDefinition im in ifaceDef.Methods)
            {
                if (im.IsStatic || !im.IsAbstract || im.HasBody) continue;
                if (!Implements(implType, ifaceRef, ifaceArgs, im))
                    unresolved.Add("interface " + display + "::" + im.Name + " not implemented by " + implType.FullName);
            }
        }
        foreach (InterfaceImplementation baseImpl in ifaceDef.Interfaces)
        {
            TypeReference substituted = SubstituteType(baseImpl.InterfaceType, ifaceArgs);
            CheckInheritedInterfaces(implType, substituted, assembly, visited, unresolved);
        }
    }

    static bool Implements(TypeDefinition implType, TypeReference ifaceRef, TypeReference[] ifaceArgs, MethodDefinition im)
    {
        string wantIface = TypeKey(ifaceRef, null);
        string wantRet = TypeKey(im.ReturnType, ifaceArgs);
        string[] wantParams = im.Parameters.Select(p => TypeKey(p.ParameterType, ifaceArgs)).ToArray();
        TypeDefinition cur = implType;
        TypeReference[] curArgs = null;
        while (cur != null)
        {
            foreach (MethodDefinition m in cur.Methods)
            {
                if (m.IsAbstract) continue;
                if (m.HasOverrides)
                    foreach (MethodReference ov in m.Overrides)
                    {
                        if (ov.Name != im.Name || ov.GenericParameters.Count != im.GenericParameters.Count ||
                            ov.Parameters.Count != im.Parameters.Count) continue;
                        if (TypeKey(ov.DeclaringType, curArgs) != wantIface) continue;
                        TypeReference[] ovArgs = TypeArgsOf(ov.DeclaringType, curArgs);
                        if (TypeKey(ov.ReturnType, ovArgs) != wantRet) continue;
                        bool match = true;
                        for (int k = 0; k < wantParams.Length; k++)
                            if (TypeKey(ov.Parameters[k].ParameterType, ovArgs) != wantParams[k]) { match = false; break; }
                        if (match) return true;
                    }
                if (!m.IsPublic || !m.IsVirtual || m.IsStatic) continue;
                if (m.Name != im.Name || m.GenericParameters.Count != im.GenericParameters.Count ||
                    m.Parameters.Count != im.Parameters.Count) continue;
                if (TypeKey(m.ReturnType, curArgs) != wantRet) continue;
                bool sigMatch = true;
                for (int k = 0; k < wantParams.Length; k++)
                    if (TypeKey(m.Parameters[k].ParameterType, curArgs) != wantParams[k]) { sigMatch = false; break; }
                if (sigMatch) return true;
            }
            if (cur.BaseType == null) break;
            TypeReference nextRef = cur.BaseType;
            curArgs = TypeArgsOf(nextRef, curArgs);
            cur = nextRef.Resolve();
        }
        return false;
    }

    static TypeReference[] TypeArgsOf(TypeReference typeRef, TypeReference[] outerArgs)
    {
        var gi = typeRef as GenericInstanceType;
        if (gi == null) return null;
        var args = new TypeReference[gi.GenericArguments.Count];
        for (int i = 0; i < args.Length; i++)
            args[i] = SubstituteType(gi.GenericArguments[i], outerArgs);
        return args;
    }

    static TypeReference SubstituteType(TypeReference tr, TypeReference[] typeArgs)
    {
        if (tr == null || typeArgs == null) return tr;
        var gp = tr as GenericParameter;
        if (gp != null && gp.Type == GenericParameterType.Type && gp.Position >= 0 && gp.Position < typeArgs.Length)
            return typeArgs[gp.Position];
        var gi = tr as GenericInstanceType;
        if (gi != null)
        {
            var copy = new GenericInstanceType(gi.ElementType);
            foreach (TypeReference a in gi.GenericArguments) copy.GenericArguments.Add(SubstituteType(a, typeArgs));
            return copy;
        }
        var arr = tr as ArrayType;
        if (arr != null)
        {
            var copy = new ArrayType(SubstituteType(arr.ElementType, typeArgs), arr.Rank);
            return copy;
        }
        var byref = tr as ByReferenceType;
        if (byref != null) return new ByReferenceType(SubstituteType(byref.ElementType, typeArgs));
        var ptr = tr as PointerType;
        if (ptr != null) return new PointerType(SubstituteType(ptr.ElementType, typeArgs));
        var req = tr as RequiredModifierType;
        if (req != null) return new RequiredModifierType(SubstituteType(req.ModifierType, typeArgs), SubstituteType(req.ElementType, typeArgs));
        var opt = tr as OptionalModifierType;
        if (opt != null) return new OptionalModifierType(SubstituteType(opt.ModifierType, typeArgs), SubstituteType(opt.ElementType, typeArgs));
        return tr;
    }

    static string AssemblyOf(TypeReference tr)
    {
        TypeDefinition resolved = null;
        try { resolved = tr.Resolve(); }
        catch { }
        if (resolved != null && resolved.Module != null && resolved.Module.Assembly != null)
            return resolved.Module.Assembly.Name.Name.ToLowerInvariant();
        TypeReference outer = tr;
        while (outer.DeclaringType != null) outer = outer.DeclaringType;
        var anr = outer.Scope as AssemblyNameReference;
        if (anr != null) return anr.Name.ToLowerInvariant();
        var mod = outer.Scope as ModuleDefinition;
        if (mod != null && mod.Assembly != null) return mod.Assembly.Name.Name.ToLowerInvariant();
        return outer.Scope != null ? outer.Scope.Name.ToLowerInvariant() : "";
    }

    // Assembly-qualified canonical key for signature and type equality comparisons.
    static string TypeKey(TypeReference tr, TypeReference[] typeArgs)
    {
        if (tr == null) return "";
        var gp = tr as GenericParameter;
        if (gp != null)
        {
            if (gp.Type == GenericParameterType.Method) return "!!" + gp.Position;
            if (typeArgs != null && gp.Position >= 0 && gp.Position < typeArgs.Length)
                return TypeKey(typeArgs[gp.Position], null);
            return "!" + gp.Position;
        }
        var gi = tr as GenericInstanceType;
        if (gi != null)
            return TypeKey(gi.ElementType, null) + "<" + string.Join(",", gi.GenericArguments.Select(a => TypeKey(a, typeArgs))) + ">";
        var arr = tr as ArrayType;
        if (arr != null)
            return TypeKey(arr.ElementType, typeArgs) + "[" + new string(',', arr.Rank - 1) + "]";
        var byref = tr as ByReferenceType;
        if (byref != null) return TypeKey(byref.ElementType, typeArgs) + "&";
        var ptr = tr as PointerType;
        if (ptr != null) return TypeKey(ptr.ElementType, typeArgs) + "*";
        var req = tr as RequiredModifierType;
        if (req != null) return TypeKey(req.ElementType, typeArgs) + " modreq(" + TypeKey(req.ModifierType, typeArgs) + ")";
        var opt = tr as OptionalModifierType;
        if (opt != null) return TypeKey(opt.ElementType, typeArgs) + " modopt(" + TypeKey(opt.ModifierType, typeArgs) + ")";
        var spec = tr as TypeSpecification;
        if (spec != null) return TypeKey(spec.ElementType, typeArgs);
        return "[" + AssemblyOf(tr) + "]" + tr.FullName;
    }

    static string TypeDisplay(TypeReference tr, TypeReference[] typeArgs)
    {
        if (tr == null) return "";
        var gp = tr as GenericParameter;
        if (gp != null)
        {
            if (gp.Type == GenericParameterType.Method) return "!!" + gp.Position;
            if (typeArgs != null && gp.Position >= 0 && gp.Position < typeArgs.Length)
                return TypeDisplay(typeArgs[gp.Position], null);
            return "!" + gp.Position;
        }
        var gi = tr as GenericInstanceType;
        if (gi != null)
            return gi.ElementType.FullName + "<" + string.Join(",", gi.GenericArguments.Select(a => TypeDisplay(a, typeArgs))) + ">";
        var arr = tr as ArrayType;
        if (arr != null)
            return TypeDisplay(arr.ElementType, typeArgs) + "[" + new string(',', arr.Rank - 1) + "]";
        var byref = tr as ByReferenceType;
        if (byref != null) return TypeDisplay(byref.ElementType, typeArgs) + "&";
        var ptr = tr as PointerType;
        if (ptr != null) return TypeDisplay(ptr.ElementType, typeArgs) + "*";
        var spec = tr as TypeSpecification;
        if (spec != null) return TypeDisplay(spec.ElementType, typeArgs);
        return tr.FullName;
    }

    static MethodDefinition FindVirtual(TypeReference baseTypeRef, MethodDefinition md)
    {
        string wantRet = TypeKey(md.ReturnType, null);
        string[] wantParams = md.Parameters.Select(p => TypeKey(p.ParameterType, null)).ToArray();
        TypeReference curRef = baseTypeRef;
        TypeReference[] curArgs = null;
        while (curRef != null)
        {
            curArgs = TypeArgsOf(curRef, curArgs);
            TypeDefinition t = curRef.Resolve();
            if (t == null) break;
            foreach (MethodDefinition m in t.Methods)
            {
                if (!m.IsVirtual || m.Name != md.Name || m.GenericParameters.Count != md.GenericParameters.Count ||
                    m.Parameters.Count != md.Parameters.Count) continue;
                if (TypeKey(m.ReturnType, curArgs) != wantRet) continue;
                bool match = true;
                for (int k = 0; k < wantParams.Length; k++)
                    if (TypeKey(m.Parameters[k].ParameterType, curArgs) != wantParams[k]) { match = false; break; }
                if (match) return m;
            }
            curRef = t.BaseType;
        }
        return null;
    }

    static string Convention(MethodReference m)
    {
        return (m.HasThis ? "instance" : "static") + (m.ExplicitThis ? " explicit-this" : "") + " " + m.CallingConvention;
    }

    static bool HasInternalsAccess(AssemblyDefinition target, AssemblyDefinition from)
    {
        if (target == null || from == null) return false;
        if (target == from) return true;
        string fromName = from.Name.Name;
        byte[] fromKey = from.Name.PublicKey;
        bool fromSigned = fromKey != null && fromKey.Length > 0;
        string fromKeyHex = fromSigned ? BitConverter.ToString(fromKey).Replace("-", "") : null;
        bool targetSigned = target.Name.PublicKey != null && target.Name.PublicKey.Length > 0;
        foreach (CustomAttribute attr in target.CustomAttributes)
        {
            if (attr.AttributeType.FullName != "System.Runtime.CompilerServices.InternalsVisibleToAttribute") continue;
            if (!attr.HasConstructorArguments || attr.ConstructorArguments.Count != 1) continue;
            var raw = attr.ConstructorArguments[0].Value as string;
            if (string.IsNullOrWhiteSpace(raw)) continue;
            string[] parts = raw.Split(',');
            string friendName = parts[0].Trim();
            if (!string.Equals(friendName, fromName, StringComparison.OrdinalIgnoreCase)) continue;
            string wantedKey = null;
            bool badProp = false;
            for (int i = 1; i < parts.Length; i++)
            {
                string part = parts[i].Trim();
                if (part.Length == 0) continue;
                int eq = part.IndexOf('=');
                if (eq <= 0) { badProp = true; break; }
                string k = part.Substring(0, eq).Trim();
                string v = part.Substring(eq + 1).Trim();
                if (string.Equals(k, "PublicKey", StringComparison.OrdinalIgnoreCase)) wantedKey = v;
                else { badProp = true; break; }
            }
            if (badProp) continue;
            if (wantedKey != null)
            {
                if (fromSigned && string.Equals(wantedKey, fromKeyHex, StringComparison.OrdinalIgnoreCase))
                    return true;
            }
            else if (!targetSigned)
            {
                return true;
            }
        }
        return false;
    }

    // The type, and every type it is nested in, is visible from `from`'s assembly (respecting InternalsVisibleTo).
    static bool Accessible(TypeDefinition type, TypeDefinition from)
    {
        bool internals = HasInternalsAccess(type.Module.Assembly, from.Module.Assembly);
        for (TypeDefinition t = type; t != null; t = t.DeclaringType)
        {
            if (t.IsPublic || t.IsNestedPublic) continue;
            if (internals && (t.IsNotPublic || t.IsNestedAssembly || t.IsNestedFamilyOrAssembly)) continue;
            if ((t.IsNestedFamily || t.IsNestedFamilyOrAssembly) && Derives(from, t.DeclaringType)) continue;
            if (internals && t.IsNestedFamilyAndAssembly && Derives(from, t.DeclaringType)) continue;
            return false;
        }
        return true;
    }

    // A member seen from another assembly: public, protected from a subclass, or internal when InternalsVisibleTo grants it.
    static bool MemberAccessible(bool isPublic, bool isFamily, bool isAssembly, bool isFamAndAssem, TypeDefinition declaring, TypeDefinition from)
    {
        if (isPublic) return true;
        bool internals = HasInternalsAccess(declaring.Module.Assembly, from.Module.Assembly);
        if (isAssembly && internals) return true;
        if (isFamily && Derives(from, declaring)) return true;
        if (isFamAndAssem && internals && Derives(from, declaring)) return true;
        return false;
    }

    static bool Derives(TypeDefinition type, TypeDefinition ancestor)
    {
        for (TypeDefinition t = type; t != null; t = t.BaseType == null ? null : t.BaseType.Resolve())
            if (t == ancestor || t.FullName == ancestor.FullName && string.Equals(t.Module.Assembly.Name.Name, ancestor.Module.Assembly.Name.Name, StringComparison.OrdinalIgnoreCase)) return true;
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
        return scope != null && string.Equals(scope.Name, assembly, StringComparison.OrdinalIgnoreCase);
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
            if (string.Equals(reference.Name, name, StringComparison.OrdinalIgnoreCase)) return Pinned;
            return base.Resolve(reference);
        }
    }
}

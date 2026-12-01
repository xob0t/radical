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
//   RecoveredRepairs bind <dll> <assembly name> <dir of that assembly> [--search <dir>]...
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
    public static int Run(string dll, string assembly, string dir, params string[] searchDirs)
    {
        // The named assembly comes from <dir> only (the dll's own folder may hold another one of that name); the
        // rest from the dll's folder, then any fallback --search directories (Unity managed/BCL, then rewind/assemblies).
        var resolver = new PinnedResolver(assembly, Path.Combine(Path.GetFullPath(dir), assembly + ".dll"));
        var seenDirs = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        string dllDir = Path.GetDirectoryName(Path.GetFullPath(dll));
        if (!string.IsNullOrEmpty(dllDir) && seenDirs.Add(dllDir))
            resolver.AddSearchDirectory(dllDir);
        if (searchDirs != null)
            foreach (string s in searchDirs)
            {
                if (string.IsNullOrEmpty(s) || !Directory.Exists(s)) continue;
                string full = Path.GetFullPath(s);
                if (seenDirs.Add(full)) resolver.AddSearchDirectory(full);
            }
        var read = new ReaderParameters { AssemblyResolver = resolver, ReadingMode = ReadingMode.Immediate, InMemory = true };
        ModuleDefinition module = ModuleDefinition.ReadModule(dll, read);
        Console.WriteLine(assembly + ": bound to " + resolver.Pinned.MainModule.FileName);
        var unresolved = new SortedSet<string>(StringComparer.Ordinal);
        int types = 0, members = 0;
        foreach (TypeReference t in module.GetTypeReferences())
        {
            if (!Scoped(t, assembly)) continue;
            types++;
            string missingAsm;
            TypeDefinition def = TryResolveType(t, out missingAsm);
            if (missingAsm != null) unresolved.Add("type " + t.FullName + " (missing assembly " + missingAsm + ")");
            else if (def == null) unresolved.Add("type " + t.FullName);
        }
        foreach (MemberReference m in module.GetMemberReferences())
        {
            TypeReference owner = m.DeclaringType;
            if (owner == null) continue;
            var spec = owner as GenericInstanceType;
            if (!Scoped(spec != null ? spec.ElementType : owner, assembly)) continue;
            members++;
            IMemberDefinition def = null;
            string missingAsm = null;
            var field = m as FieldReference;
            var method = m as MethodReference;
            if (field != null) def = TryResolveField(field, out missingAsm);
            else if (method != null) def = TryResolveMethod(method, out missingAsm);
            if (missingAsm != null) unresolved.Add((field != null ? "field " : "method ") + m.FullName + " (missing assembly " + missingAsm + ")");
            else if (def == null) unresolved.Add((field != null ? "field " : "method ") + m.FullName);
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
                    string ignoredMissing;
                    FieldDefinition fd = TryResolveField(fr, out ignoredMissing);
                    if (fd == null) continue;  // reported above
                    bool staticOp = i.OpCode.Code == Code.Ldsfld || i.OpCode.Code == Code.Stsfld || i.OpCode.Code == Code.Ldsflda;
                    bool instanceOp = i.OpCode.Code == Code.Ldfld || i.OpCode.Code == Code.Stfld || i.OpCode.Code == Code.Ldflda;
                    if ((staticOp && !fd.IsStatic) || (instanceOp && fd.IsStatic))
                        unresolved.Add("field " + fr.FullName + ": " + i.OpCode.Name + " on " + (fd.IsStatic ? "a static" : "an instance") + " field" + where);
                    string missingBase, missingAsm;
                    if (!Accessible(fd.DeclaringType, user.DeclaringType, out missingBase, out missingAsm))
                        unresolved.Add("field " + fr.FullName + ": " + AccessError(missingBase, missingAsm) + where);
                    else if (!MemberAccessible(fd.IsPublic, fd.IsFamily || fd.IsFamilyOrAssembly,
                                               fd.IsAssembly || fd.IsFamilyOrAssembly, fd.IsFamilyAndAssembly,
                                               fd.DeclaringType, user.DeclaringType, out missingBase, out missingAsm))
                        unresolved.Add("field " + fr.FullName + ": " + AccessError(missingBase, missingAsm) + where);
                }
                else
                {
                    string ignoredMissing;
                    MethodDefinition md = TryResolveMethod(mr, out ignoredMissing);
                    if (md == null) continue;
                    string missingBase, missingAsm;
                    if (!Accessible(md.DeclaringType, user.DeclaringType, out missingBase, out missingAsm))
                        unresolved.Add("method " + mr.FullName + ": " + AccessError(missingBase, missingAsm) + where);
                    else if (!MemberAccessible(md.IsPublic, md.IsFamily || md.IsFamilyOrAssembly,
                                               md.IsAssembly || md.IsFamilyOrAssembly, md.IsFamilyAndAssembly,
                                               md.DeclaringType, user.DeclaringType, out missingBase, out missingAsm))
                        unresolved.Add("method " + mr.FullName + ": " + AccessError(missingBase, missingAsm) + where);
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
                string missingAsm;
                MethodDefinition gmDef = TryResolveMethod(gm, out missingAsm);
                if (missingAsm != null) unresolved.Add("method " + gm.FullName + " (missing assembly " + missingAsm + ") (in " + md.FullName + ")");
                else if (gmDef == null) unresolved.Add("method " + gm.FullName + " (in " + md.FullName + ")");
            }
        // A game type deriving from one of the assembly's types, or implementing one of its interfaces.
        foreach (TypeDefinition t in module.GetTypes())
        {
            if (t.BaseType != null && Scoped(t.BaseType, assembly))
            {
                string baseMissingAsm;
                TypeDefinition baseDef = TryResolveType(t.BaseType, out baseMissingAsm);
                if (baseMissingAsm != null)
                {
                    unresolved.Add("type " + t.FullName + " derives from " + t.BaseType.FullName + " (missing assembly " + baseMissingAsm + ")");
                }
                else if (baseDef != null)
                {
                    if (baseDef.IsSealed) unresolved.Add("type " + t.FullName + " derives from the sealed " + baseDef.FullName);
                    string accMissingBase, accMissingAsm;
                    if (!Accessible(baseDef, t, out accMissingBase, out accMissingAsm))
                        unresolved.Add("type " + t.FullName + " derives from " + (accMissingAsm != null ? baseDef.FullName + " (" + AccessError(accMissingBase, accMissingAsm) + ")" : "the inaccessible " + baseDef.FullName));
                    foreach (MethodDefinition md in t.Methods.Where(x => x.IsVirtual && x.IsReuseSlot))
                    {
                        string virtMissingBase, virtMissingAsm;
                        MethodDefinition over = FindVirtual(t.BaseType, md, out virtMissingBase, out virtMissingAsm);
                        if (virtMissingAsm != null)
                            unresolved.Add("override " + md.FullName + " (cannot resolve base type " + virtMissingBase + ": missing assembly " + virtMissingAsm + ")");
                        else if (over == null) unresolved.Add("override " + md.FullName + " (no virtual " + md.Name + " in " + baseDef.FullName + ")");
                        else if (over.IsFinal) unresolved.Add("override " + md.FullName + " (" + over.FullName + " is final)");
                        else
                        {
                            string ovMissingBase, ovMissingAsm;
                            if (!MemberAccessible(over.IsPublic, over.IsFamily || over.IsFamilyOrAssembly,
                                                  over.IsAssembly || over.IsFamilyOrAssembly, over.IsFamilyAndAssembly,
                                                  over.DeclaringType, t, out ovMissingBase, out ovMissingAsm))
                                unresolved.Add("override " + md.FullName + " (" + over.FullName + " " +
                                               (ovMissingAsm != null ? AccessError(ovMissingBase, ovMissingAsm) : "isn't accessible") + ")");
                        }
                    }
                }
            }
            // Explicit overrides (interface implementations or base overrides) targeting the assembly.
            foreach (MethodDefinition md in t.Methods)
                foreach (MethodReference ov in md.Overrides)
                {
                    if (ov.DeclaringType == null || !Scoped(ov.DeclaringType, assembly)) continue;
                    string ovMissingAsm;
                    MethodDefinition odef = TryResolveMethod(ov, out ovMissingAsm);
                    if (ovMissingAsm != null) unresolved.Add("override " + md.FullName + " -> " + ov.FullName + " (missing assembly " + ovMissingAsm + ")");
                    else if (odef == null) unresolved.Add("override " + md.FullName + " -> " + ov.FullName);
                    else if (!odef.IsVirtual) unresolved.Add("override " + md.FullName + " (" + odef.FullName + " is not virtual)");
                    else if (odef.IsFinal) unresolved.Add("override " + md.FullName + " (" + odef.FullName + " is final)");
                }
            // Direct interface implementations targeting the assembly: must be an accessible interface.
            foreach (InterfaceImplementation impl in t.Interfaces)
            {
                if (!Scoped(impl.InterfaceType, assembly)) continue;
                string ifMissingAsm;
                TypeDefinition ifaceDef = TryResolveType(impl.InterfaceType, out ifMissingAsm);
                if (ifaceDef == null) continue;  // reported above by GetTypeReferences
                if (!ifaceDef.IsInterface)
                {
                    unresolved.Add("type " + t.FullName + " implements non-interface " + ifaceDef.FullName);
                    continue;
                }
                string accMissingBase, accMissingAsm;
                if (!Accessible(ifaceDef, t, out accMissingBase, out accMissingAsm))
                    unresolved.Add("type " + t.FullName + " implements " +
                                   (accMissingAsm != null ? "interface " + ifaceDef.FullName + " (" + AccessError(accMissingBase, accMissingAsm) + ")"
                                                          : "inaccessible interface " + ifaceDef.FullName));
            }
            // Concrete types must implement every abstract instance method of every interface from the assembly they
            // implement directly, through a base class (including abstract bases), or through a base interface.
            // Unresolvable base types outside the target assembly are skipped lazily unless needed to decide a check.
            if (!t.IsInterface && !t.IsAbstract)
            {
                var visited = new HashSet<string>(StringComparer.Ordinal);
                TypeDefinition cur = t;
                TypeReference[] curArgs = null;
                int depth = 0;
                while (cur != null && depth++ < 64)
                {
                    foreach (InterfaceImplementation impl in cur.Interfaces)
                    {
                        TypeReference ifaceRef = SubstituteType(impl.InterfaceType, curArgs);
                        CheckInheritedInterfaces(t, ifaceRef, assembly, visited, unresolved);
                    }
                    if (cur.BaseType == null) break;
                    TypeReference nextRef = cur.BaseType;
                    bool nextInTarget = Scoped(nextRef, assembly);
                    if (!nextInTarget && IsCoreRoot(nextRef)) break;
                    curArgs = TypeArgsOf(nextRef, curArgs);
                    string missingAsm;
                    cur = TryResolveType(nextRef, out missingAsm);
                    if (missingAsm != null)
                    {
                        if (nextInTarget)
                            unresolved.Add("type " + t.FullName + ": cannot resolve base type " + nextRef.FullName + " (missing assembly " + missingAsm + ")");
                        break;
                    }
                }
            }
        }
        Console.WriteLine(assembly + ": " + types + " types, " + members + " members referenced; " + unresolved.Count + " unresolved");
        foreach (string u in unresolved) Console.WriteLine("UNRESOLVED " + u);
        return unresolved.Count == 0 ? 0 : 1;
    }

    static string AccessError(string missingBase, string missingAsm)
    {
        if (missingAsm != null)
            return "cannot verify accessibility (cannot resolve base type " + missingBase + ": missing assembly " + missingAsm + ")";
        return "not accessible";
    }

    static bool IsCoreRoot(TypeReference tr)
    {
        if (tr == null) return true;
        string full = tr.FullName;
        return full == "System.Object" || full == "System.ValueType" || full == "System.Enum" ||
               full == "System.Delegate" || full == "System.MulticastDelegate";
    }

    static string ScopeName(TypeReference tr)
    {
        if (tr == null) return "";
        while (tr is TypeSpecification) tr = ((TypeSpecification)tr).ElementType;
        while (tr.DeclaringType != null) tr = tr.DeclaringType;
        var anr = tr.Scope as AssemblyNameReference;
        if (anr != null) return anr.Name;
        var mod = tr.Scope as ModuleDefinition;
        if (mod != null && mod.Assembly != null) return mod.Assembly.Name.Name;
        return tr.Scope != null ? tr.Scope.Name : "";
    }

    static TypeDefinition TryResolveType(TypeReference tr, out string missingAssembly)
    {
        missingAssembly = null;
        if (tr == null) return null;
        var td = tr as TypeDefinition;
        if (td != null) return td;
        try
        {
            return tr.Resolve();
        }
        catch (AssemblyResolutionException ex)
        {
            missingAssembly = ex.AssemblyReference != null ? ex.AssemblyReference.Name : ScopeName(tr);
            return null;
        }
    }

    static FieldDefinition TryResolveField(FieldReference fr, out string missingAssembly)
    {
        missingAssembly = null;
        if (fr == null) return null;
        var fd = fr as FieldDefinition;
        if (fd != null) return fd;
        try
        {
            return fr.Resolve();
        }
        catch (AssemblyResolutionException ex)
        {
            missingAssembly = ex.AssemblyReference != null ? ex.AssemblyReference.Name : ScopeName(fr.DeclaringType);
            return null;
        }
    }

    static MethodDefinition TryResolveMethod(MethodReference mr, out string missingAssembly)
    {
        missingAssembly = null;
        if (mr == null) return null;
        var md = mr as MethodDefinition;
        if (md != null) return md;
        try
        {
            return mr.Resolve();
        }
        catch (AssemblyResolutionException ex)
        {
            missingAssembly = ex.AssemblyReference != null ? ex.AssemblyReference.Name : ScopeName(mr.DeclaringType);
            return null;
        }
    }

    static void CheckInheritedInterfaces(TypeDefinition implType, TypeReference ifaceRef, string assembly,
                                         HashSet<string> visited, SortedSet<string> unresolved)
    {
        string key = TypeKey(ifaceRef, null);
        if (!visited.Add(key)) return;
        bool scopedToTarget = Scoped(ifaceRef, assembly);
        string missingAsm;
        TypeDefinition ifaceDef = TryResolveType(ifaceRef, out missingAsm);
        if (missingAsm != null)
        {
            if (scopedToTarget)
                unresolved.Add("interface " + TypeDisplay(ifaceRef, null) + " on " + implType.FullName + " (missing assembly " + missingAsm + ")");
            return;
        }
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
                string missingBase, missingBaseAsm;
                if (!Implements(implType, ifaceRef, ifaceArgs, im, out missingBase, out missingBaseAsm))
                {
                    if (missingBaseAsm != null)
                        unresolved.Add("interface " + display + "::" + im.Name + " on " + implType.FullName +
                                       ": cannot resolve base type " + missingBase + " (missing assembly " + missingBaseAsm + ")");
                    else
                        unresolved.Add("interface " + display + "::" + im.Name + " not implemented by " + implType.FullName);
                }
            }
        }
        foreach (InterfaceImplementation baseImpl in ifaceDef.Interfaces)
        {
            TypeReference substituted = SubstituteType(baseImpl.InterfaceType, ifaceArgs);
            CheckInheritedInterfaces(implType, substituted, assembly, visited, unresolved);
        }
    }

    static bool Implements(TypeDefinition implType, TypeReference ifaceRef, TypeReference[] ifaceArgs, MethodDefinition im,
                           out string missingBase, out string missingAssembly)
    {
        missingBase = null;
        missingAssembly = null;
        string wantIface = TypeKey(ifaceRef, null);
        string wantRet = TypeKey(im.ReturnType, ifaceArgs);
        string[] wantParams = im.Parameters.Select(p => TypeKey(p.ParameterType, ifaceArgs)).ToArray();
        TypeDefinition cur = implType;
        TypeReference[] curArgs = null;
        int depth = 0;
        while (cur != null && depth++ < 64)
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
            string missingAsm;
            cur = TryResolveType(nextRef, out missingAsm);
            if (missingAsm != null)
            {
                missingBase = nextRef.FullName;
                missingAssembly = missingAsm;
                return false;
            }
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
        var td = tr as TypeDefinition;
        if (td != null && td.Module != null && td.Module.Assembly != null)
            return td.Module.Assembly.Name.Name.ToLowerInvariant();
        string ignored;
        TypeDefinition resolved = TryResolveType(tr, out ignored);
        if (resolved != null && resolved.Module != null && resolved.Module.Assembly != null)
            return resolved.Module.Assembly.Name.Name.ToLowerInvariant();
        return ScopeName(tr).ToLowerInvariant();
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

    static MethodDefinition FindVirtual(TypeReference baseTypeRef, MethodDefinition md,
                                        out string missingBase, out string missingAssembly)
    {
        missingBase = null;
        missingAssembly = null;
        string wantRet = TypeKey(md.ReturnType, null);
        string[] wantParams = md.Parameters.Select(p => TypeKey(p.ParameterType, null)).ToArray();
        TypeReference curRef = baseTypeRef;
        TypeReference[] curArgs = null;
        int depth = 0;
        while (curRef != null && depth++ < 64)
        {
            curArgs = TypeArgsOf(curRef, curArgs);
            string missingAsm;
            TypeDefinition t = TryResolveType(curRef, out missingAsm);
            if (missingAsm != null)
            {
                missingBase = curRef.FullName;
                missingAssembly = missingAsm;
                return null;
            }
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
    static bool Accessible(TypeDefinition type, TypeDefinition from, out string missingBase, out string missingAssembly)
    {
        missingBase = null;
        missingAssembly = null;
        bool internals = HasInternalsAccess(type.Module.Assembly, from.Module.Assembly);
        for (TypeDefinition t = type; t != null; t = t.DeclaringType)
        {
            if (t.IsPublic || t.IsNestedPublic) continue;
            if (internals && (t.IsNotPublic || t.IsNestedAssembly || t.IsNestedFamilyOrAssembly)) continue;
            if ((t.IsNestedFamily || t.IsNestedFamilyOrAssembly) && Derives(from, t.DeclaringType, out missingBase, out missingAssembly)) continue;
            if (missingAssembly != null) return false;
            if (internals && t.IsNestedFamilyAndAssembly && Derives(from, t.DeclaringType, out missingBase, out missingAssembly)) continue;
            return false;
        }
        return true;
    }

    // A member seen from another assembly: public, protected from a subclass, or internal when InternalsVisibleTo grants it.
    static bool MemberAccessible(bool isPublic, bool isFamily, bool isAssembly, bool isFamAndAssem, TypeDefinition declaring, TypeDefinition from,
                                 out string missingBase, out string missingAssembly)
    {
        missingBase = null;
        missingAssembly = null;
        if (isPublic) return true;
        bool internals = HasInternalsAccess(declaring.Module.Assembly, from.Module.Assembly);
        if (isAssembly && internals) return true;
        if (isFamily && Derives(from, declaring, out missingBase, out missingAssembly)) return true;
        if (missingAssembly != null) return false;
        if (isFamAndAssem && internals && Derives(from, declaring, out missingBase, out missingAssembly)) return true;
        return false;
    }

    static bool Derives(TypeDefinition type, TypeDefinition ancestor, out string missingBase, out string missingAssembly)
    {
        missingBase = null;
        missingAssembly = null;
        string firstMissingBase = null;
        string firstMissingAsm = null;
        int depth = 0;
        for (TypeDefinition t = type; t != null && depth++ < 64; )
        {
            if (t == ancestor || (t.FullName == ancestor.FullName &&
                string.Equals(t.Module.Assembly.Name.Name, ancestor.Module.Assembly.Name.Name, StringComparison.OrdinalIgnoreCase)))
                return true;
            if (t.BaseType == null) break;
            if (ancestor.FullName != "System.Object" && t.BaseType.FullName == "System.Object") break;
            string missingAsm;
            TypeDefinition next = TryResolveType(t.BaseType, out missingAsm);
            if (missingAsm != null)
            {
                firstMissingBase = t.BaseType.FullName;
                firstMissingAsm = missingAsm;
                break;
            }
            t = next;
        }
        // a nested type sees its outer types' protected members too
        if (type != null && type.DeclaringType != null)
        {
            string outerMissingBase, outerMissingAsm;
            if (Derives(type.DeclaringType, ancestor, out outerMissingBase, out outerMissingAsm))
                return true;
            if (firstMissingAsm == null && outerMissingAsm != null)
            {
                firstMissingBase = outerMissingBase;
                firstMissingAsm = outerMissingAsm;
            }
        }
        missingBase = firstMissingBase;
        missingAssembly = firstMissingAsm;
        return false;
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
        readonly Dictionary<string, AssemblyDefinition> cache = new Dictionary<string, AssemblyDefinition>(StringComparer.OrdinalIgnoreCase);
        readonly HashSet<string> missing = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        public readonly AssemblyDefinition Pinned;

        public PinnedResolver(string name, string file)
        {
            this.name = name;
            foreach (string d in GetSearchDirectories()) RemoveSearchDirectory(d);
            Pinned = AssemblyDefinition.ReadAssembly(file, new ReaderParameters { AssemblyResolver = this, InMemory = true });
        }

        public override AssemblyDefinition Resolve(AssemblyNameReference reference)
        {
            return Resolve(reference, null);
        }

        public override AssemblyDefinition Resolve(AssemblyNameReference reference, ReaderParameters parameters)
        {
            if (reference == null) throw new ArgumentNullException("reference");
            if (string.Equals(reference.Name, name, StringComparison.OrdinalIgnoreCase)) return Pinned;
            AssemblyDefinition cached;
            if (cache.TryGetValue(reference.FullName, out cached)) return cached;
            if (missing.Contains(reference.FullName)) throw new AssemblyResolutionException(reference);
            if (parameters == null) parameters = new ReaderParameters { AssemblyResolver = this, InMemory = true };
            else
            {
                if (parameters.AssemblyResolver == null) parameters.AssemblyResolver = this;
                parameters.InMemory = true;
            }
            try
            {
                AssemblyDefinition asm = base.Resolve(reference, parameters);
                cache[reference.FullName] = asm;
                return asm;
            }
            catch (AssemblyResolutionException)
            {
                missing.Add(reference.FullName);
                throw;
            }
        }

        protected override void Dispose(bool disposing)
        {
            if (disposing)
            {
                foreach (AssemblyDefinition asm in cache.Values) asm.Dispose();
                cache.Clear();
                if (Pinned != null) Pinned.Dispose();
            }
            base.Dispose(disposing);
        }
    }
}

using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;

// Where an assembly names another one: every instruction whose operand names a type of that assembly anywhere (the
// member's declaring type, its signature, a generic argument), then every other place in the metadata that does (base
// types, interfaces, fields, method signatures, locals, custom attributes and their arguments, type references), and
// every P/Invoke into a native module whose name starts with one of the given prefixes. It matches by the assembly a
// type reference is scoped to. Attributes are read on every custom-attribute provider (Providers), parameters and
// return values included. Adapted from tools/downgrade/compat/check/Inventory.cs in xob0t/t2d-no-fate-vita (MIT),
// which matches by type-name prefix.
//
// The native check (PInvokes) is separate from the assembly one: a prohibition of native modules holds with no
// forbidden assembly at all.
//
// The driver uses it for a game pack's forbidden assemblies (docs/game-pack.md): the IL it writes must name them
// nowhere. A pack's own passes may use it too (Names, AllTypes, Find).
//
//   RecoveredRepairs refs <dll> <assembly name> [<out.tsv>] [--native <prefix>]...
//
// prints "<assembly>: N members at S sites in M methods; K other references", and with out.tsv one line per member
// (member, sites, methods) and per other reference. Only member and method names, no code.
static class AssemblyRefs
{
    public class Report
    {
        public readonly Dictionary<string, int> Sites = new Dictionary<string, int>(StringComparer.Ordinal);
        public readonly Dictionary<string, SortedSet<string>> Users = new Dictionary<string, SortedSet<string>>(StringComparer.Ordinal);
        public readonly SortedSet<string> Other = new SortedSet<string>(StringComparer.Ordinal);
        public int SiteCount { get { return Sites.Values.Sum(); } }
        public int MethodCount { get { return Users.Values.SelectMany(u => u).Distinct().Count(); } }
        public int Total { get { return SiteCount + Other.Count; } }
        public string Summary(string assembly)
        {
            return assembly + ": " + Sites.Count + " members at " + SiteCount + " sites in " + MethodCount + " methods; " + Other.Count + " other references";
        }
    }

    // Whether the type, or any type it is built from, is scoped to the assembly.
    public static bool Names(TypeReference type, string assembly)
    {
        return Names(type, assembly, 0);
    }

    static bool Names(TypeReference type, string assembly, int depth)
    {
        if (type == null || depth > 32) return false;
        var generic = type as GenericInstanceType;
        if (generic != null && generic.GenericArguments.Any(a => Names(a, assembly, depth + 1))) return true;
        var modified = type as IModifierType;
        if (modified != null && Names(modified.ModifierType, assembly, depth + 1)) return true;
        var pointer = type as FunctionPointerType;
        if (pointer != null && (Names(pointer.ReturnType, assembly, depth + 1) || pointer.Parameters.Any(p => Names(p.ParameterType, assembly, depth + 1)))) return true;
        var spec = type as TypeSpecification;
        if (spec != null) return Names(spec.ElementType, assembly, depth + 1);
        if (type.IsGenericParameter) return false;
        while (type.DeclaringType != null) type = type.DeclaringType;
        var scope = type.Scope as AssemblyNameReference;
        return scope != null && string.Equals(scope.Name, assembly, StringComparison.OrdinalIgnoreCase);
    }

    public static bool Names(MemberReference member, string assembly)
    {
        var type = member as TypeReference;
        if (type != null) return Names(type, assembly);
        if (Names(member.DeclaringType, assembly)) return true;
        var field = member as FieldReference;
        if (field != null) return Names(field.FieldType, assembly);
        var method = member as MethodReference;
        if (method == null) return false;
        var instance = method as GenericInstanceMethod;
        if (instance != null && instance.GenericArguments.Any(a => Names(a, assembly))) return true;
        MethodReference element = instance != null ? instance.ElementMethod : method;
        return Names(element.ReturnType, assembly) || element.Parameters.Any(p => Names(p.ParameterType, assembly));
    }

    static string Describe(MemberReference member)
    {
        var method = member as MethodReference;
        if (method != null)
        {
            MethodReference element = method is GenericInstanceMethod ? ((GenericInstanceMethod)method).ElementMethod : method;
            return element.DeclaringType.FullName + "::" + element.Name + "(" + string.Join(",", element.Parameters.Select(p => p.ParameterType.FullName)) + ")";
        }
        var field = member as FieldReference;
        if (field != null) return field.DeclaringType.FullName + "::" + field.Name;
        return member.FullName;
    }

    // The attribute's type and constructor, and every argument, named or not, at any depth: a typeof(T) is a
    // TypeReference value, a Type[] or object[] is an array of arguments, and an object parameter holds its value
    // boxed, as an argument inside the argument.
    public static bool Names(CustomAttribute attribute, string assembly)
    {
        if (Names(attribute.AttributeType, assembly) || Names((MemberReference)attribute.Constructor, assembly)) return true;
        if (!attribute.HasConstructorArguments && !attribute.HasFields && !attribute.HasProperties) return false;
        IEnumerable<CustomAttributeArgument> args = attribute.ConstructorArguments
            .Concat(attribute.Fields.Select(f => f.Argument)).Concat(attribute.Properties.Select(p => p.Argument));
        return args.Any(a => Names(a, assembly, 0));
    }

    static bool Names(CustomAttributeArgument argument, string assembly, int depth)
    {
        if (depth > 32) return false;
        if (Names(argument.Type, assembly)) return true;
        object value = argument.Value;
        if (value is TypeReference) return Names((TypeReference)value, assembly);
        if (value is CustomAttributeArgument) return Names((CustomAttributeArgument)value, assembly, depth + 1);
        var array = value as CustomAttributeArgument[];
        return array != null && array.Any(e => Names(e, assembly, depth + 1));
    }

    static void Attributes(Report r, string where, ICustomAttributeProvider provider, string assembly)
    {
        if (provider == null || !provider.HasCustomAttributes) return;
        foreach (CustomAttribute a in provider.CustomAttributes)
            if (Names(a, assembly)) r.Other.Add("attribute	" + where + " [" + a.AttributeType.FullName + "]");
    }

    // Every custom-attribute provider in the module, with where it is: the assembly, the module, and for each type
    // (nested ones too) the type, its generic parameters, its interface implementations, its fields, properties and
    // events, and its methods with their generic parameters, parameters and return values. An attribute's typeof()
    // argument is stored as a type name in the attribute's blob, not as a type reference, so on a parameter or a
    // return value nothing else in the file would show it.
    public static IEnumerable<KeyValuePair<string, ICustomAttributeProvider>> Providers(ModuleDefinition module)
    {
        if (module.Assembly != null) yield return Provider("assembly", module.Assembly);
        yield return Provider("module", module);
        foreach (TypeDefinition type in AllTypes(module.Types))
        {
            string owner = type.FullName;
            yield return Provider(owner, type);
            foreach (GenericParameter g in type.GenericParameters)
            {
                yield return Provider(owner + " <" + g.Name + ">", g);
#if CECIL_0_11
                foreach (GenericParameterConstraint c in g.Constraints)
                    yield return Provider(owner + " <" + g.Name + "> : " + c.ConstraintType.FullName, c);
#endif
            }
            foreach (InterfaceImplementation i in type.Interfaces) yield return Provider(owner + " : " + i.InterfaceType.FullName, i);
            foreach (FieldDefinition field in type.Fields) yield return Provider(owner + "::" + field.Name, field);
            foreach (PropertyDefinition property in type.Properties) yield return Provider(owner + "::" + property.Name, property);
            foreach (EventDefinition e in type.Events) yield return Provider(owner + "::" + e.Name, e);
            foreach (MethodDefinition method in type.Methods)
            {
                string user = Repairs.Engine.Name(method);
                yield return Provider(user, method);
                foreach (GenericParameter g in method.GenericParameters)
                {
                    yield return Provider(user + " <" + g.Name + ">", g);
#if CECIL_0_11
                    foreach (GenericParameterConstraint c in g.Constraints)
                        yield return Provider(user + " <" + g.Name + "> : " + c.ConstraintType.FullName, c);
#endif
                }
                foreach (ParameterDefinition p in method.Parameters) yield return Provider(user + " parameter " + p.Name, p);
                yield return Provider(user + " return", method.MethodReturnType);
            }
        }
    }

    static KeyValuePair<string, ICustomAttributeProvider> Provider(string where, ICustomAttributeProvider provider)
    {
        return new KeyValuePair<string, ICustomAttributeProvider>(where, provider);
    }

    // P/Invokes into a native module whose name starts with one of the prefixes (ignoring case): "pinvoke" lines.
    public static SortedSet<string> PInvokes(ModuleDefinition module, string[] native)
    {
        var found = new SortedSet<string>(StringComparer.Ordinal);
        if (native.Length == 0) return found;
        foreach (TypeDefinition type in AllTypes(module.Types))
            foreach (MethodDefinition method in type.Methods)
                if (method.HasPInvokeInfo && method.PInvokeInfo.Module != null &&
                    native.Any(n => method.PInvokeInfo.Module.Name.StartsWith(n, StringComparison.OrdinalIgnoreCase)))
                    found.Add("pinvoke	" + Repairs.Engine.Name(method) + " -> " + method.PInvokeInfo.Module.Name);
        return found;
    }

    public static IEnumerable<TypeDefinition> AllTypes(IEnumerable<TypeDefinition> types)
    {
        foreach (TypeDefinition type in types)
        {
            yield return type;
            foreach (TypeDefinition nested in AllTypes(type.NestedTypes)) yield return nested;
        }
    }

    // typeRefs: also the module's type reference table and assembly references. Cecil keeps a read module's table as
    // the file had it, so these mean something only for an assembly as read from disk.
    public static Report Find(ModuleDefinition module, string assembly, bool typeRefs = true)
    {
        return Find(module, assembly, new string[0], typeRefs);
    }

    // native: a P/Invoke into a module whose name starts with one of these (ignoring case) counts as a reference too.
    public static Report Find(ModuleDefinition module, string assembly, string[] native, bool typeRefs = true)
    {
        var r = new Report();
        if (typeRefs)
        {
            foreach (TypeReference reference in module.GetTypeReferences())
                if (Names(reference, assembly)) r.Other.Add("typeref\t" + reference.FullName);
            foreach (AssemblyNameReference a in module.AssemblyReferences)
                if (string.Equals(a.Name, assembly, StringComparison.OrdinalIgnoreCase)) r.Other.Add("assemblyref\t" + a.FullName);
        }
        foreach (KeyValuePair<string, ICustomAttributeProvider> provider in Providers(module))
            Attributes(r, provider.Key, provider.Value, assembly);
        foreach (string pinvoke in PInvokes(module, native)) r.Other.Add(pinvoke);
        foreach (TypeDefinition type in AllTypes(module.Types))
        {
            string owner = type.FullName;
            if (type.BaseType != null && Names(type.BaseType, assembly)) r.Other.Add("base\t" + owner + " : " + type.BaseType.FullName);
            foreach (InterfaceImplementation i in type.Interfaces)
                if (Names(i.InterfaceType, assembly)) r.Other.Add("interface\t" + owner + " : " + i.InterfaceType.FullName);
            foreach (GenericParameter g in type.GenericParameters)
#if CECIL_0_11
                foreach (GenericParameterConstraint c in g.Constraints)
                    if (Names(c.ConstraintType, assembly)) r.Other.Add("constraint\t" + owner);
#else
                foreach (TypeReference c in g.Constraints)
                    if (Names(c, assembly)) r.Other.Add("constraint\t" + owner);
#endif
            foreach (FieldDefinition field in type.Fields)
                if (Names(field.FieldType, assembly)) r.Other.Add("field\t" + owner + "::" + field.Name + " : " + field.FieldType.FullName);
            foreach (PropertyDefinition property in type.Properties)
                if (Names(property.PropertyType, assembly)) r.Other.Add("property\t" + owner + "::" + property.Name);
            foreach (EventDefinition e in type.Events)
                if (Names(e.EventType, assembly)) r.Other.Add("event\t" + owner + "::" + e.Name);
            foreach (MethodDefinition method in type.Methods)
            {
                string user = Repairs.Engine.Name(method);
                foreach (GenericParameter g in method.GenericParameters)
#if CECIL_0_11
                    foreach (GenericParameterConstraint c in g.Constraints)
                        if (Names(c.ConstraintType, assembly)) r.Other.Add("constraint\t" + user);
#else
                    foreach (TypeReference c in g.Constraints)
                        if (Names(c, assembly)) r.Other.Add("constraint\t" + user);
#endif
                if (Names(method.ReturnType, assembly) || method.Parameters.Any(p => Names(p.ParameterType, assembly)))
                    r.Other.Add("signature\t" + user);
                foreach (MethodReference o in method.Overrides)
                    if (Names((MemberReference)o, assembly)) r.Other.Add("override\t" + user);
                if (!method.HasBody) continue;
                foreach (VariableDefinition v in method.Body.Variables)
                    if (Names(v.VariableType, assembly)) r.Other.Add("local\t" + user + " V" + v.Index + " : " + v.VariableType.FullName);
                foreach (ExceptionHandler h in method.Body.ExceptionHandlers)
                    if (h.CatchType != null && Names(h.CatchType, assembly)) r.Other.Add("catch\t" + user);
                foreach (Instruction instruction in method.Body.Instructions)
                {
                    var member = instruction.Operand as MemberReference;
                    var site = instruction.Operand as CallSite;
                    bool names = member != null ? Names(member, assembly)
                               : site != null && (Names(site.ReturnType, assembly) || site.Parameters.Any(p => Names(p.ParameterType, assembly)));
                    if (!names) continue;
                    string name = member != null ? Describe(member) : "calli " + site.FullName;
                    int n;
                    r.Sites[name] = r.Sites.TryGetValue(name, out n) ? n + 1 : 1;
                    SortedSet<string> users;
                    if (!r.Users.TryGetValue(name, out users)) r.Users[name] = users = new SortedSet<string>(StringComparer.Ordinal);
                    users.Add(user);
                }
            }
        }
        return r;
    }

    public static void Write(Report r, string path)
    {
        using (var w = new StreamWriter(path))
        {
            foreach (KeyValuePair<string, int> kv in r.Sites.OrderBy(k => k.Key, StringComparer.Ordinal))
                w.WriteLine("member\t" + kv.Key + "\t" + kv.Value + "\t" + string.Join(" ", r.Users[kv.Key]));
            foreach (string o in r.Other) w.WriteLine(o);
        }
    }
}

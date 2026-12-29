using System.Reflection.Metadata;
using System.Reflection.PortableExecutable;
using System.Security;
using System.Text;

namespace Dn2Cpp.Radical;

// A UnityEvent's persistent calls name their methods in the game's data, and UnityEventBase finds each by reflection on
// the target object's own type (Type.GetMethod walks its bases), or, without a target, on the type the call names. No
// IL names those methods, and often not the target's type: --trim-reflection strips the type's member tables (the call
// then throws PlatformNotSupportedException), and the method itself is stripped when nothing else calls it (an engine
// or package method such as SpriteRenderer.set_flipX or Selectable.Select).
//
// tools/recovered/persistent_calls.py lists the targets from the data (assembly, type, method). This turns them into a
// link.xml that dn2cpp's preservation reads: each target type keeps its reflection metadata (preserve="nothing" keeps
// the type; dn2cpp keeps a preserved type's member tables and its bases'), and the method, by name with every overload,
// is preserved on each class of the target's base chain that declares it. Nothing else is kept.
internal static class PersistentCalls
{
    private sealed record TypeDef(MetadataReader Reader, TypeDefinitionHandle Handle, string Assembly, string FullName);

    // Reads object-mode argument types from column 5 (semicolon-separated "Namespace.Type, Assembly" entries).
    // Returns null when the TSV has no data rows (empty scan) or has an Object-mode row without column 5
    // (older 4-column TSVs), so RadicalBackend falls back to ParameterScan instead of suppressing it.
    internal static List<(string Assembly, string Type)>? ReadArgTypes(string listPath)
    {
        var result = new List<(string Assembly, string Type)>();
        var seen = new HashSet<(string, string)>();
        bool hasRows = false;
        bool missingObjectArgColumn = false;
        foreach (string raw in File.ReadLines(listPath))
        {
            if (raw.Length == 0 || raw[0] == '#') continue;
            string[] f = raw.Split('\t');
            if (f.Length < 3 || f[1].Length == 0 || f[2].Length == 0) continue;
            hasRows = true;
            if (f.Length < 5)
            {
                if (f.Length >= 4 && f[3].Split(',').Any(m => m.Trim().Equals("Object", StringComparison.Ordinal)))
                    missingObjectArgColumn = true;
                continue;
            }
            if (f[4].Length == 0) continue;
            foreach (string entry in f[4].Split(';'))
            {
                string trimmed = entry.Trim();
                if (trimmed.Length == 0) continue;
                int sep = trimmed.LastIndexOf(", ", StringComparison.Ordinal);
                string typeName = (sep >= 0 ? trimmed[..sep] : trimmed).Trim();
                string asmName = sep >= 0 ? trimmed[(sep + 2)..].Trim() : "";
                if (typeName.Length == 0) continue;
                if (typeName.Contains("[[", StringComparison.Ordinal) && !typeName.EndsWith("]]", StringComparison.Ordinal))
                    continue;
                if (seen.Add((asmName, typeName)))
                    result.Add((asmName, typeName));
            }
        }
        return !hasRows || missingObjectArgColumn ? null : result;
    }

    // Writes <outDir>/persistent-calls.link.xml from the list; returns its path, or null when no target was found.
    internal static string? WriteLinkXml(string listPath, IEnumerable<string> assemblies, string outDir)
    {
        var targets = new List<(string Assembly, string Type, string Method)>();
        foreach (string raw in File.ReadLines(listPath))
        {
            if (raw.Length == 0 || raw[0] == '#') continue;
            string[] f = raw.Split('\t');
            if (f.Length < 3 || f[1].Length == 0 || f[2].Length == 0) continue;
            targets.Add((f[0], f[1], f[2]));
        }
        var argTypes = ReadArgTypes(listPath);

        var readers = new List<PEReader>();
        var byName = new Dictionary<string, List<TypeDef>>(StringComparer.Ordinal);
        try
        {
            foreach (string path in assemblies.Distinct(StringComparer.OrdinalIgnoreCase))
            {
                if (!File.Exists(path)) continue;
                var pe = new PEReader(File.OpenRead(path));
                if (!pe.HasMetadata) { pe.Dispose(); continue; }
                readers.Add(pe);
                var r = pe.GetMetadataReader();
                if (!r.IsAssembly) continue;
                string asm = r.GetString(r.GetAssemblyDefinition().Name);
                foreach (var h in r.TypeDefinitions)
                {
                    var t = new TypeDef(r, h, asm, FullName(r, h));
                    if (!byName.TryGetValue(t.FullName, out var list))
                        byName[t.FullName] = list = new List<TypeDef>();
                    list.Add(t);
                }
            }

            // assembly -> type -> methods it declares (empty: the type only)
            var rules = new SortedDictionary<string, SortedDictionary<string, SortedSet<string>>>(StringComparer.Ordinal);
            void Rule(TypeDef t, string? method)
            {
                if (!rules.TryGetValue(t.Assembly, out var types))
                    rules[t.Assembly] = types = new SortedDictionary<string, SortedSet<string>>(StringComparer.Ordinal);
                if (!types.TryGetValue(t.FullName, out var methods))
                    types[t.FullName] = methods = new SortedSet<string>(StringComparer.Ordinal);
                if (method is not null) methods.Add(method);
            }

            int missingTypes = 0, missingMethods = 0;
            foreach (var (asm, type, method) in targets)
            {
                var t = Find(byName, type, asm);
                if (t is null)
                {
                    Console.Error.WriteLine($"persistent calls: no type {type} ({asm}) for {method}");
                    missingTypes++;
                    continue;
                }
                Rule(t, null);
                bool declared = false;
                for (var c = t; c is not null; c = BaseOf(byName, c))
                {
                    if (!Declares(c, method)) continue;
                    Rule(c, method);
                    declared = true;
                }
                if (!declared)
                {
                    Console.Error.WriteLine($"persistent calls: {type} and its bases declare no {method}");
                    missingMethods++;
                }
            }
            // Keep each Object-mode argument type's reflection entry so PersistentCall.GetObjectCall's
            // Type.GetType(m_ObjectArgumentAssemblyTypeName) resolves it under --trim-reflection.
            if (argTypes is not null)
            {
                foreach (var (asm, type) in argTypes)
                {
                    var t = Find(byName, type, asm);
                    if (t is not null)
                        Rule(t, null);
                }
            }
            if (rules.Count == 0) return null;

            var sb = new StringBuilder();
            sb.Append("<!-- The targets of the game's UnityEvent persistent calls (tools/recovered/persistent_calls.py). -->\n");
            sb.Append("<linker>\n");
            foreach (var (asm, types) in rules)
            {
                sb.Append($"  <assembly fullname=\"{Esc(asm)}\">\n");
                foreach (var (type, methods) in types)
                {
                    if (methods.Count == 0)
                    {
                        sb.Append($"    <type fullname=\"{Esc(type)}\" preserve=\"nothing\" />\n");
                        continue;
                    }
                    sb.Append($"    <type fullname=\"{Esc(type)}\">\n");
                    foreach (string m in methods)
                        sb.Append($"      <method name=\"{Esc(m)}\" />\n");
                    sb.Append("    </type>\n");
                }
                sb.Append("  </assembly>\n");
            }
            sb.Append("</linker>\n");
            Directory.CreateDirectory(outDir);
            string outPath = Path.Combine(outDir, "persistent-calls.link.xml");
            File.WriteAllText(outPath, sb.ToString(), new UTF8Encoding(false));
            int typeCount = rules.Values.Sum(t => t.Count);
            Console.Error.WriteLine($"persistent calls: {targets.Count} targets kept through {typeCount} types "
                + $"({missingTypes} types and {missingMethods} methods not found)");
            return outPath;
        }
        finally
        {
            foreach (var pe in readers) pe.Dispose();
        }
    }

    private static string Esc(string s) => SecurityElement.Escape(s) ?? s;

    // A type's reflection name: Namespace.Name, nested types after '+'.
    private static string FullName(MetadataReader r, TypeDefinitionHandle h)
    {
        var td = r.GetTypeDefinition(h);
        string name = r.GetString(td.Name);
        var outer = td.GetDeclaringType();
        if (!outer.IsNil) return FullName(r, outer) + "+" + name;
        string ns = r.GetString(td.Namespace);
        return ns.Length == 0 ? name : ns + "." + name;
    }

    private static string FullName(MetadataReader r, TypeReferenceHandle h)
    {
        var tr = r.GetTypeReference(h);
        string name = r.GetString(tr.Name);
        if (tr.ResolutionScope.Kind == HandleKind.TypeReference)
            return FullName(r, (TypeReferenceHandle)tr.ResolutionScope) + "+" + name;
        string ns = r.GetString(tr.Namespace);
        return ns.Length == 0 ? name : ns + "." + name;
    }

    // The type of that name, from the named assembly if it has one ("UnityEngine" is a facade: any will do).
    private static TypeDef? Find(Dictionary<string, List<TypeDef>> byName, string fullName, string? asm)
    {
        if (!byName.TryGetValue(fullName, out var list) || list.Count == 0) return null;
        return list.FirstOrDefault(t => string.Equals(t.Assembly, asm, StringComparison.OrdinalIgnoreCase)) ?? list[0];
    }

    private static TypeDef? BaseOf(Dictionary<string, List<TypeDef>> byName, TypeDef t)
    {
        var r = t.Reader;
        var b = r.GetTypeDefinition(t.Handle).BaseType;
        if (b.IsNil) return null;
        switch (b.Kind)
        {
            case HandleKind.TypeDefinition:
                return new TypeDef(r, (TypeDefinitionHandle)b, t.Assembly, FullName(r, (TypeDefinitionHandle)b));
            case HandleKind.TypeReference:
                return Find(byName, FullName(r, (TypeReferenceHandle)b), ScopeAssembly(r, (TypeReferenceHandle)b));
            case HandleKind.TypeSpecification:
            {
                // A generic instantiation: GENERICINST (CLASS | VALUETYPE) TypeDefOrRef <args>.
                var blob = r.GetBlobReader(r.GetTypeSpecification((TypeSpecificationHandle)b).Signature);
                if (blob.ReadSignatureTypeCode() != SignatureTypeCode.GenericTypeInstance) return null;
                blob.ReadCompressedInteger();
                var def = blob.ReadTypeHandle();
                if (def.Kind == HandleKind.TypeDefinition)
                    return new TypeDef(r, (TypeDefinitionHandle)def, t.Assembly, FullName(r, (TypeDefinitionHandle)def));
                if (def.Kind == HandleKind.TypeReference)
                    return Find(byName, FullName(r, (TypeReferenceHandle)def), ScopeAssembly(r, (TypeReferenceHandle)def));
                return null;
            }
            default:
                return null;
        }
    }

    private static string? ScopeAssembly(MetadataReader r, TypeReferenceHandle h)
    {
        var scope = r.GetTypeReference(h).ResolutionScope;
        while (scope.Kind == HandleKind.TypeReference)
            scope = r.GetTypeReference((TypeReferenceHandle)scope).ResolutionScope;
        return scope.Kind == HandleKind.AssemblyReference
            ? r.GetString(r.GetAssemblyReference((AssemblyReferenceHandle)scope).Name)
            : null;
    }

    private static bool Declares(TypeDef t, string method)
    {
        var r = t.Reader;
        foreach (var mh in r.GetTypeDefinition(t.Handle).GetMethods())
            if (r.StringComparer.Equals(r.GetMethodDefinition(mh).Name, method))
                return true;
        return false;
    }
}

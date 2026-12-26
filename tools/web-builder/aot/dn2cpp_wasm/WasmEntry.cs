// Browser WebAssembly JSExport wrapper around RadicalDn2Cpp (Dn2Cpp.Transpiler + RadicalBackend).
using System.Reflection.Metadata;
using System.Reflection.PortableExecutable;
using System.Runtime.InteropServices.JavaScript;
using System.Runtime.Versioning;
using Dn2Cpp;
using Dn2Cpp.Radical;

// Top-level no-op entrypoint required by Microsoft.NET.Sdk.WebAssembly OutputType=Exe.
return;

[SupportedOSPlatform("browser")]
public static partial class RadicalDn2CppWasmExports
{
    private static bool AnyGameAssemblyReferencesUiElements(string inputPath, IEnumerable<string> refPaths)
    {
        var allPaths = new List<string> { inputPath };
        allPaths.AddRange(refPaths);
        foreach (string path in allPaths)
        {
            if (!File.Exists(path)) continue;
            string name = Path.GetFileNameWithoutExtension(path);
            if (name.Equals("UnityEngine", StringComparison.OrdinalIgnoreCase)
                || name.Equals("UnityEngine.UI", StringComparison.OrdinalIgnoreCase)
                || name.StartsWith("UnityEngine.", StringComparison.OrdinalIgnoreCase)
                || RadicalCallIntrinsics.IsCoreLibOrBcl(name))
                continue;
            try
            {
                using var fs = File.OpenRead(path);
                using var pe = new PEReader(fs);
                if (!pe.HasMetadata) continue;
                var reader = pe.GetMetadataReader();
                foreach (var arh in reader.AssemblyReferences)
                {
                    string refName = reader.GetString(reader.GetAssemblyReference(arh).Name);
                    if (refName.Equals("UnityEngine.UIElementsModule", StringComparison.OrdinalIgnoreCase))
                        return true;
                }
            }
            catch
            {
                return true;
            }
        }
        return false;
    }

    private static IEnumerable<string> ReadAssemblyReferences(string dllPath)
    {
        using var fs = File.OpenRead(dllPath);
        using var pe = new PEReader(fs);
        if (!pe.HasMetadata)
            return Array.Empty<string>();
        var reader = pe.GetMetadataReader();
        var names = new List<string>(reader.AssemblyReferences.Count);
        foreach (var arh in reader.AssemblyReferences)
        {
            names.Add(reader.GetString(reader.GetAssemblyReference(arh).Name));
        }
        return names;
    }

    private static bool TryResolveReferences(
        string inputPath,
        List<string> refs,
        out List<string> resolvedRefs,
        out string? error)
    {
        resolvedRefs = new List<string>(refs.Count);
        error = null;

        if (string.IsNullOrWhiteSpace(inputPath) || !File.Exists(inputPath))
        {
            error = $"error: input assembly not found: {inputPath}";
            return false;
        }

        var seenFileNames = new HashSet<string>(StringComparer.OrdinalIgnoreCase)
        {
            Path.GetFileName(inputPath),
        };
        string? coreLibPath = Path.GetFileName(inputPath)
            .Equals("System.Private.CoreLib.dll", StringComparison.OrdinalIgnoreCase)
            ? inputPath
            : null;
        bool hasRuntimeShim = Path.GetFileName(inputPath)
            .Equals("Dn2Cpp.Runtime.dll", StringComparison.OrdinalIgnoreCase);

        foreach (string rawRef in refs)
        {
            if (!File.Exists(rawRef))
            {
                error = $"error: reference assembly not found: {rawRef}";
                return false;
            }
            string fileName = Path.GetFileName(rawRef);
            if (!seenFileNames.Add(fileName))
                continue;
            resolvedRefs.Add(rawRef);
            if (fileName.Equals("System.Private.CoreLib.dll", StringComparison.OrdinalIgnoreCase))
                coreLibPath = rawRef;
            if (fileName.Equals("Dn2Cpp.Runtime.dll", StringComparison.OrdinalIgnoreCase))
                hasRuntimeShim = true;
        }

        // In browser WASM, Assembly.Location is empty so AutoRef=false; if a sibling
        // Dn2Cpp.Runtime.dll exists under AppContext.BaseDirectory, include it explicitly.
        if (!hasRuntimeShim && !string.IsNullOrEmpty(AppContext.BaseDirectory))
        {
            string baseShim = Path.Combine(AppContext.BaseDirectory, "Dn2Cpp.Runtime.dll");
            if (File.Exists(baseShim))
            {
                resolvedRefs.Add(baseShim);
                seenFileNames.Add(Path.GetFileName(baseShim));
                hasRuntimeShim = true;
            }
        }

        if (coreLibPath is null)
        {
            error = "error: browser WASM transpilation requires an explicit System.Private.CoreLib.dll "
                + "in references (AutoRef is disabled because Assembly.Location is unavailable in WASM)";
            return false;
        }
        if (!hasRuntimeShim)
        {
            error = "error: browser WASM transpilation requires Dn2Cpp.Runtime.dll in references "
                + "or next to the runtime in AppContext.BaseDirectory";
            return false;
        }

        // Resolve the transitive BCL/framework reference closure from the directory containing
        // System.Private.CoreLib.dll so AutoRef=false never leaves referenced framework assemblies
        // unloaded. Fail with an actionable diagnostic if any referenced framework assembly is missing.
        string? bclDir = Path.GetDirectoryName(coreLibPath);
        var loadedNames = new HashSet<string>(
            seenFileNames.Select(Path.GetFileNameWithoutExtension)!,
            StringComparer.OrdinalIgnoreCase);
        var queue = new Queue<string>();
        queue.Enqueue(inputPath);
        foreach (string r in resolvedRefs) queue.Enqueue(r);

        var missingFramework = new SortedSet<string>(StringComparer.OrdinalIgnoreCase);
        while (queue.Count > 0)
        {
            string cur = queue.Dequeue();
            IEnumerable<string> asmRefs;
            try
            {
                asmRefs = ReadAssemblyReferences(cur);
            }
            catch (Exception ex)
            {
                error = $"error: failed to read PE metadata from {cur}: {ex.Message}";
                return false;
            }

            foreach (string refName in asmRefs)
            {
                if (loadedNames.Contains(refName)) continue;
                if (!RadicalCallIntrinsics.IsCoreLibOrBcl(refName)) continue;

                string? candidate = !string.IsNullOrEmpty(bclDir)
                    ? Path.Combine(bclDir, refName + ".dll")
                    : null;
                if (candidate is not null && File.Exists(candidate))
                {
                    loadedNames.Add(refName);
                    seenFileNames.Add(refName + ".dll");
                    resolvedRefs.Add(candidate);
                    queue.Enqueue(candidate);
                }
                else
                {
                    missingFramework.Add(refName + ".dll");
                }
            }
        }

        if (missingFramework.Count > 0)
        {
            error = "error: missing required .NET framework reference assemblies next to "
                + $"{coreLibPath}: {string.Join(", ", missingFramework)}";
            return false;
        }

        return true;
    }

    [JSExport]
    public static int Transpile(
        string inputPath,
        string refsJoined,
        string outDir,
        string rootAssembliesJoined,
        bool rootAllAppMethods,
        string preserveListsJoined,
        string? persistentCalls,
        string? engineClasses,
        bool trimReflection,
        bool keepUiToolkit,
        int splitBytes)
    {
        var rawRefs = string.IsNullOrEmpty(refsJoined)
            ? new List<string>()
            : refsJoined.Split('\n', StringSplitOptions.RemoveEmptyEntries).ToList();
        var roots = string.IsNullOrEmpty(rootAssembliesJoined)
            ? new List<string>()
            : rootAssembliesJoined.Split('\n', StringSplitOptions.RemoveEmptyEntries).ToList();
        var preserves = string.IsNullOrEmpty(preserveListsJoined)
            ? new List<string>()
            : preserveListsJoined.Split('\n', StringSplitOptions.RemoveEmptyEntries).ToList();

        if (!TryResolveReferences(inputPath, rawRefs, out var refs, out var refError))
        {
            Console.Error.WriteLine(refError);
            return 2;
        }

        foreach (var pl in preserves)
        {
            if (!File.Exists(pl))
            {
                Console.Error.WriteLine($"error: --preserve-list file not found: {pl}");
                return 2;
            }
        }
        if (!string.IsNullOrEmpty(engineClasses) && !File.Exists(engineClasses))
        {
            Console.Error.WriteLine($"error: --engine-classes file not found: {engineClasses}");
            return 2;
        }
        if (!string.IsNullOrEmpty(persistentCalls) && !File.Exists(persistentCalls))
        {
            Console.Error.WriteLine($"error: --persistent-calls file not found: {persistentCalls}");
            return 2;
        }

        bool stripUiToolkit = !keepUiToolkit && !AnyGameAssemblyReferencesUiElements(inputPath, refs);
        var linkXml = new List<string>();
        List<(string Assembly, string Type)>? persistentCallArgTypes = null;
        if (!string.IsNullOrEmpty(persistentCalls))
        {
            if (PersistentCalls.WriteLinkXml(persistentCalls, refs.Prepend(inputPath), outDir) is { } lx)
                linkXml.Add(lx);
            persistentCallArgTypes = PersistentCalls.ReadArgTypes(persistentCalls);
        }

        var options = new TranspileOptions
        {
            Input = inputPath,
            References = refs,
            OutDir = outDir,
            SplitBytes = splitBytes > 0 ? splitBytes : (1 << 20),
            AutoRef = false,
            DefaultRefDir = AppContext.BaseDirectory,
            UseILDiet = false,
            StrippingLevel = StrippingLevel.High,
            ReflectionTrimLevel = trimReflection ? ReflectionTrimLevel.Conservative : ReflectionTrimLevel.None,
            FloatSemantics = FloatSemantics.Ieee32,
            LinkXmlFiles = linkXml,
            Backend = new RadicalBackend(
                rootAllAppMethods: rootAllAppMethods,
                rootAssemblies: roots,
                preserveListPaths: preserves,
                trimEngineMetadata: trimReflection,
                invokerUnitDir: outDir,
                stripUiToolkit: stripUiToolkit,
                persistentCallArgTypes: persistentCallArgTypes,
                dataEngineClasses: string.IsNullOrEmpty(engineClasses) ? null : File.ReadAllLines(engineClasses)),
        };
        return TranspileDriver.Run(options);
    }
}

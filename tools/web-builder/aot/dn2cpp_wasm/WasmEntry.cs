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

    [JSExport]
    public static int Transpile(
        string inputPath,
        string refsJoined,
        string outDir,
        string rootAssembliesJoined,
        string preserveListsJoined,
        string? persistentCalls,
        string? engineClasses,
        bool trimReflection,
        bool keepUiToolkit,
        int splitBytes)
    {
        var refs = string.IsNullOrEmpty(refsJoined)
            ? new List<string>()
            : refsJoined.Split('\n', StringSplitOptions.RemoveEmptyEntries).ToList();
        var roots = string.IsNullOrEmpty(rootAssembliesJoined)
            ? new List<string>()
            : rootAssembliesJoined.Split('\n', StringSplitOptions.RemoveEmptyEntries).ToList();
        var preserves = string.IsNullOrEmpty(preserveListsJoined)
            ? new List<string>()
            : preserveListsJoined.Split('\n', StringSplitOptions.RemoveEmptyEntries).ToList();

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
            DefaultRefDir = "/dn2cpp-refs",
            UseILDiet = false,
            StrippingLevel = StrippingLevel.High,
            ReflectionTrimLevel = trimReflection ? ReflectionTrimLevel.Conservative : ReflectionTrimLevel.None,
            FloatSemantics = FloatSemantics.Ieee32,
            LinkXmlFiles = linkXml,
            Backend = new RadicalBackend(
                rootAllAppMethods: roots.Count == 0,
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

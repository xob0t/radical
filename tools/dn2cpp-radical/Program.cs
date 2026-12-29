// RadicalDn2Cpp CLI: drives dn2cpp's TranspileDriver with RadicalBackend.
using System.Reflection.Metadata;
using System.Reflection.PortableExecutable;
using Dn2Cpp;
using Dn2Cpp.Radical;

string input = "";
string outDir = ".";
bool autoRef = true;
bool useILDiet = false;
bool verbose = false;
bool measure = false;
bool rootAll = true;
bool trimReflection = false;
bool keepUiToolkit = false;
// --float-semantics mono: Unity Mono's double float32 intermediates (PC parity runs against the real game only).
var floatSemantics = FloatSemantics.Ieee32;
var references = new List<string>();
var directPInvokes = new List<string>();
var rootAssemblies = new List<string>();
var preserveLists = new List<string>();
var reflectionRoots = new List<string>();
string? persistentCalls = null;
string? engineClasses = null;

for (int i = 0; i < args.Length; i++)
{
    if (args[i] == "-o" && i + 1 < args.Length) outDir = args[++i];
    else if (args[i] == "-r" && i + 1 < args.Length) references.Add(args[++i]);
    else if (args[i] == "--auto-ref") autoRef = true;
    else if (args[i] == "--no-auto-ref") autoRef = false;
    else if (args[i] == "--ildiet") useILDiet = true;
    else if (args[i] == "--no-ildiet") useILDiet = false;
    else if (args[i] == "--verbose") verbose = true;
    else if (args[i] == "--measure") measure = true;
    else if (args[i] == "--no-root-all") rootAll = false;
    else if (args[i] == "--trim-reflection") trimReflection = true;
    else if (args[i] == "--keep-ui-toolkit") keepUiToolkit = true;
    else if (args[i] == "--float-semantics" && i + 1 < args.Length)
    {
        string mode = args[++i];
        if (mode == "mono") floatSemantics = FloatSemantics.Mono;
        else if (mode == "ieee32") floatSemantics = FloatSemantics.Ieee32;
        else { Console.Error.WriteLine($"error: --float-semantics takes mono or ieee32, not {mode}"); return 2; }
    }
    else if (args[i] == "--reflection-root" && i + 1 < args.Length) reflectionRoots.Add(args[++i]);
    else if (args[i] == "--direct-pinvoke" && i + 1 < args.Length) directPInvokes.Add(args[++i]);
    else if (args[i] == "--root-assembly" && i + 1 < args.Length) rootAssemblies.Add(args[++i]);
    else if (args[i] == "--preserve-list" && i + 1 < args.Length) preserveLists.Add(args[++i]);
    else if (args[i] == "--persistent-calls" && i + 1 < args.Length) persistentCalls = args[++i];
    else if (args[i] == "--engine-classes" && i + 1 < args.Length) engineClasses = args[++i];
    else if (!args[i].StartsWith("-", StringComparison.Ordinal) && string.IsNullOrEmpty(input)) input = args[i];
    else
    {
        Console.Error.WriteLine($"error: unknown argument: {args[i]}");
        return 2;
    }
}

if (string.IsNullOrEmpty(input))
{
    Console.Error.WriteLine("usage: RadicalDn2Cpp <input.dll> [-r <ref.dll>...] [-o <outDir>] [--auto-ref] [--root-assembly <name>...] [--preserve-list <file>...] [--persistent-calls <file>] [--engine-classes <file>] [--direct-pinvoke '*'] [--keep-ui-toolkit] [--float-semantics mono|ieee32] [--verbose]");
    return 2;
}

foreach (var pl in preserveLists)
{
    if (!File.Exists(pl))
    {
        Console.Error.WriteLine($"error: --preserve-list file not found: {pl}");
        return 2;
    }
}

// Unity 6000's UnityEngine.UI ships UIToolkitInteroperabilityBridge, PanelEventHandler, and
// PanelRaycaster, which unconditionally pull in UIElementsModule, PropertiesModule, IMGUIModule,
// and InputForUIModule even for pure UGUI games. Strip that unused interop chain automatically
// whenever no non-UnityEngine.UI game/plugin assembly references UnityEngine.UIElementsModule
// (unless --keep-ui-toolkit is passed).
static bool AnyGameAssemblyReferencesUiElements(string inputPath, IEnumerable<string> refPaths)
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
        catch (Exception ex)
        {
            Console.Error.WriteLine($"warning: could not inspect {path} for UnityEngine.UIElementsModule references ({ex.Message}); keeping UI Toolkit");
            return true;
        }
    }
    return false;
}

bool stripUiToolkit = !keepUiToolkit && !AnyGameAssemblyReferencesUiElements(input, references);
if (stripUiToolkit)
    Console.Error.WriteLine("ui toolkit: stripping unused UnityEngine.UIElements interop (pass --keep-ui-toolkit to keep)");

if (engineClasses is not null && !File.Exists(engineClasses))
{
    Console.Error.WriteLine($"error: --engine-classes file not found: {engineClasses}");
    return 2;
}
if (persistentCalls is not null && !File.Exists(persistentCalls))
{
    Console.Error.WriteLine($"error: --persistent-calls file not found: {persistentCalls}");
    return 2;
}
// The methods the game's UnityEvents call by name (PersistentCalls.cs), as a link.xml dn2cpp's preservation reads.
var linkXml = new List<string>();
List<(string Assembly, string Type)>? persistentCallArgTypes = null;
if (persistentCalls is not null)
{
    if (PersistentCalls.WriteLinkXml(persistentCalls, references.Prepend(input), outDir) is { } persistentLinkXml)
    {
        linkXml.Add(persistentLinkXml);
        persistentCallArgTypes = PersistentCalls.ReadArgTypes(persistentCalls);
    }
}

int splitBytes = 1 << 20;
if (int.TryParse(Environment.GetEnvironmentVariable("DN2CPP_SPLIT_BYTES"), out int splitOverride))
    splitBytes = splitOverride;

var options = new TranspileOptions
{
    Input = input,
    References = references,
    OutDir = outDir,
    SplitBytes = splitBytes,
    AutoRef = autoRef,
    DefaultRefDir = AppContext.BaseDirectory,
    UseILDiet = useILDiet,
    StrippingLevel = StrippingLevel.High,
    // --trim-reflection is dn2cpp's Conservative level (game assemblies, delegates and the types IL names keep their
    // tables); without it nothing is trimmed. Set either way: StrippingLevel.High alone would mean Aggressive.
    ReflectionTrimLevel = trimReflection ? ReflectionTrimLevel.Conservative : ReflectionTrimLevel.None,
    FloatSemantics = floatSemantics,
    ReflectionRoots = reflectionRoots,
    LinkXmlFiles = linkXml,
    DirectPInvokes = directPInvokes,
    Measure = measure,
    Verbose = verbose,
    Backend = new RadicalBackend(rootAllAppMethods: rootAll, rootAssemblies: rootAssemblies, preserveListPaths: preserveLists,
        trimEngineMetadata: trimReflection, invokerUnitDir: outDir, stripUiToolkit: stripUiToolkit,
        persistentCallArgTypes: persistentCallArgTypes,
        dataEngineClasses: engineClasses is null ? null : File.ReadAllLines(engineClasses)),
};

return TranspileDriver.Run(options);

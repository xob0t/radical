// RadicalDn2Cpp CLI: drives dn2cpp's TranspileDriver with RadicalBackend.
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
var references = new List<string>();
var directPInvokes = new List<string>();
var rootAssemblies = new List<string>();
var preserveLists = new List<string>();
var reflectionRoots = new List<string>();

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
    else if (args[i] == "--reflection-root" && i + 1 < args.Length) reflectionRoots.Add(args[++i]);
    else if (args[i] == "--direct-pinvoke" && i + 1 < args.Length) directPInvokes.Add(args[++i]);
    else if (args[i] == "--root-assembly" && i + 1 < args.Length) rootAssemblies.Add(args[++i]);
    else if (args[i] == "--preserve-list" && i + 1 < args.Length) preserveLists.Add(args[++i]);
    else if (!args[i].StartsWith("-", StringComparison.Ordinal) && string.IsNullOrEmpty(input)) input = args[i];
    else
    {
        Console.Error.WriteLine($"error: unknown argument: {args[i]}");
        return 2;
    }
}

if (string.IsNullOrEmpty(input))
{
    Console.Error.WriteLine("usage: RadicalDn2Cpp <input.dll> [-r <ref.dll>...] [-o <outDir>] [--auto-ref] [--root-assembly <name>...] [--preserve-list <file>...] [--direct-pinvoke '*'] [--verbose]");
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

var options = new TranspileOptions
{
    Input = input,
    References = references,
    OutDir = outDir,
    AutoRef = autoRef,
    DefaultRefDir = AppContext.BaseDirectory,
    UseILDiet = useILDiet,
    StrippingLevel = StrippingLevel.High,
    TrimReflection = trimReflection,
    ReflectionRoots = reflectionRoots,
    // A UnityEvent's persistent calls, set up in the game's data, find their methods by reflection
    // (UnityEventBase.GetValidMethodInfo) on scripts whose types no IL may name, and only the first root assembly
    // keeps all its reflection. Under --trim-reflection every UnityEngine.Object class keeps its members.
    ReflectionRootBases = trimReflection ? new[] { "UnityEngine.Object" } : null,
    DirectPInvokes = directPInvokes,
    Measure = measure,
    Verbose = verbose,
    Backend = new RadicalBackend(rootAllAppMethods: rootAll, rootAssemblies: rootAssemblies, preserveListPaths: preserveLists,
        trimEngineMetadata: trimReflection),
};

return TranspileDriver.Run(options);

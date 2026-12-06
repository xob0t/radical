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
string? persistentCalls = null;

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
    else if (args[i] == "--persistent-calls" && i + 1 < args.Length) persistentCalls = args[++i];
    else if (!args[i].StartsWith("-", StringComparison.Ordinal) && string.IsNullOrEmpty(input)) input = args[i];
    else
    {
        Console.Error.WriteLine($"error: unknown argument: {args[i]}");
        return 2;
    }
}

if (string.IsNullOrEmpty(input))
{
    Console.Error.WriteLine("usage: RadicalDn2Cpp <input.dll> [-r <ref.dll>...] [-o <outDir>] [--auto-ref] [--root-assembly <name>...] [--preserve-list <file>...] [--persistent-calls <file>] [--direct-pinvoke '*'] [--verbose]");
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

if (persistentCalls is not null && !File.Exists(persistentCalls))
{
    Console.Error.WriteLine($"error: --persistent-calls file not found: {persistentCalls}");
    return 2;
}
// The methods the game's UnityEvents call by name (PersistentCalls.cs), as a link.xml dn2cpp's preservation reads.
var linkXml = new List<string>();
if (persistentCalls is not null
    && PersistentCalls.WriteLinkXml(persistentCalls, references.Prepend(input), outDir) is { } persistentLinkXml)
    linkXml.Add(persistentLinkXml);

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
    LinkXmlFiles = linkXml,
    DirectPInvokes = directPInvokes,
    Measure = measure,
    Verbose = verbose,
    Backend = new RadicalBackend(rootAllAppMethods: rootAll, rootAssemblies: rootAssemblies, preserveListPaths: preserveLists,
        trimEngineMetadata: trimReflection, invokerUnitDir: outDir),
};

return TranspileDriver.Run(options);

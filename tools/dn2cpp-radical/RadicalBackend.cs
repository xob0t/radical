// RadicalBackend: dn2cpp IEmitBackend targeting Radical's il2cpp_api.h host ABI
// (both Windows GameAssembly.dll and PS Vita static eboot.bin).
using System.Reflection;
using System.Reflection.Metadata;
using System.Reflection.Metadata.Ecma335;
using System.Text;

namespace Dn2Cpp.Radical;

internal sealed class RadicalBackend : IEmitBackend
{
    private static readonly HashSet<string> s_unityMessages = new(StringComparer.Ordinal)
    {
        "Awake", "Start", "Update", "FixedUpdate", "LateUpdate",
        "OnEnable", "OnDisable", "OnDestroy",
        "OnPreCull", "OnPreRender", "OnPostRender", "OnRenderImage", "OnWillRenderObject",
        "OnBecameVisible", "OnBecameInvisible",
        "OnApplicationQuit", "OnApplicationPause", "OnApplicationFocus",
        "OnLevelWasLoaded",
        "OnGUI", "Reset",
        "OnTriggerEnter2D", "OnTriggerStay2D", "OnTriggerExit2D",
        "OnCollisionEnter2D", "OnCollisionStay2D", "OnCollisionExit2D", "OnJointBreak2D",
        "OnTriggerEnter", "OnTriggerStay", "OnTriggerExit",
        "OnCollisionEnter", "OnCollisionStay", "OnCollisionExit",
        "OnAnimatorMove", "OnAnimatorIK",
        "OnTransformParentChanged", "OnTransformChildrenChanged",
        "OnRectTransformDimensionsChange", "OnChildRectTransformDimensionsChange", "OnCanvasGroupChanged",
        "OnDidApplyAnimationProperties",
        "OnParticleSystemStopped", "OnParticleCollision", "OnParticleTrigger",
    };

    private static readonly HashSet<string> s_scriptableObjectMessages = new(StringComparer.Ordinal)
    {
        "Awake", "OnEnable", "OnDisable", "OnDestroy", "Reset",
    };

    private static readonly HashSet<string> s_stateMachineBehaviourMethods = new(StringComparer.Ordinal)
    {
        "OnStateEnter", "OnStateUpdate", "OnStateExit",
        "OnStateMove", "OnStateIK",
        "OnStateMachineEnter", "OnStateMachineExit",
    };

    private static readonly HashSet<string> s_playableBehaviourMethods = new(StringComparer.Ordinal)
    {
        "OnGraphStart", "OnGraphStop",
        "OnPlayableCreate", "OnPlayableDestroy",
        "OnBehaviourDelay", "OnBehaviourPlay", "OnBehaviourPause",
        "PrepareData", "PrepareFrame", "ProcessFrame",
    };

    private static readonly HashSet<string> s_playableAssetMethods = new(StringComparer.Ordinal)
    {
        "CreatePlayable", "get_duration", "get_outputs",
    };

    private sealed record PreserveRule(string? Assembly, string TypeName, string? MethodName, string? FullSignature, bool AllMethods);

    private static readonly HashSet<string> s_unityEngineCoreClasses = new(StringComparer.Ordinal)
    {
        "UnityEngine.Object",
        "UnityEngine.GameObject",
        "UnityEngine.Component",
        "UnityEngine.Transform",
        "UnityEngine.Behaviour",
        "UnityEngine.MonoBehaviour",
        "UnityEngine.ScriptableObject",
        "UnityEngine.Camera",
        "UnityEngine.AudioListener",
        "UnityEngine.AudioSource",
        "UnityEngine.AudioClip",
        "UnityEngine.Renderer",
        "UnityEngine.MeshRenderer",
        "UnityEngine.MeshFilter",
        "UnityEngine.Mesh",
        "UnityEngine.Material",
        "UnityEngine.MaterialPropertyBlock",
        "UnityEngine.Shader",
        "UnityEngine.Texture",
        "UnityEngine.Texture2D",
        "UnityEngine.RenderTexture",
        "UnityEngine.Sprite",
        "UnityEngine.SerializeField",
        "UnityEngine.SerializeReference",
    };

    // UnityEngine classes the runtime looks up by name (assets::engine_class_name, managed::init,
    // managed_fields, the render and player probes): never pruned from the class table.
    private static readonly HashSet<string> s_engineLookupClasses = new(StringComparer.Ordinal)
    {
        "UnityEngine.Object", "UnityEngine.GameObject", "UnityEngine.Component", "UnityEngine.Transform",
        "UnityEngine.Behaviour", "UnityEngine.MonoBehaviour", "UnityEngine.ScriptableObject",
        "UnityEngine.Camera", "UnityEngine.Material", "UnityEngine.MeshRenderer", "UnityEngine.Renderer",
        "UnityEngine.Texture", "UnityEngine.Texture2D", "UnityEngine.Texture3D", "UnityEngine.Cubemap",
        "UnityEngine.MeshFilter", "UnityEngine.Mesh", "UnityEngine.QualitySettings", "UnityEngine.Shader",
        "UnityEngine.TextAsset", "UnityEngine.ComputeShader", "UnityEngine.AnimationClip",
        "UnityEngine.AudioListener", "UnityEngine.AudioSource", "UnityEngine.AudioClip",
        "UnityEngine.RenderTexture", "UnityEngine.RenderTextureDescriptor", "UnityEngine.RenderSettings",
        "UnityEngine.MonoScript", "UnityEngine.Font", "UnityEngine.LightmapSettings",
        "UnityEngine.SpriteRenderer", "UnityEngine.Sprite", "UnityEngine.SerializeField",
        "UnityEngine.SerializeReference", "UnityEngine.ImageConversion", "UnityEngine.GL",
        "UnityEngine.Graphics", "UnityEngine.MaterialPropertyBlock",
    };

    private readonly RadicalCallIntrinsics _callIntrinsics = new();
    private readonly bool _rootAllAppMethods;
    private readonly bool _trimEngineMetadata;
    private readonly bool _stripUiToolkit;
    private readonly List<(string Assembly, string Type)>? _persistentCallArgTypes;
    // The engine classes of the native objects in the game's data (--engine-classes, tools/recovered/engine_classes.py).
    // Radical gives each such object the managed class of its class ID; the game's IL needn't name it (a particle
    // system's GetComponent<Renderer>() never names ParticleSystemRenderer), so these are kept like the core classes.
    private readonly HashSet<string> _dataEngineClasses = new(StringComparer.Ordinal);
    private readonly HashSet<string> _rootAssemblies = new(StringComparer.OrdinalIgnoreCase);
    private readonly List<PreserveRule> _preserveRules = new();
    private readonly HashSet<string> _preserveGlobalMessages = new(StringComparer.Ordinal);
    // EngineCalledMethods: what Radical's runtime calls by name. Rooted and kept like a preserve list, always.
    private static readonly List<PreserveRule> s_engineCalledRules = ParseEngineCalledRules();
    // UnityEngine classes a game class derives from (TileBase, ScriptableObject, ...): their [RequiredByNativeCode] /
    // [UsedByNativeCode] methods are rooted (AdditionalRootMethods fills it).
    private readonly HashSet<ClassInfo> _extendedEngineBases = new();
    private readonly List<ClassInfo> _seededClasses = new();
    private readonly HashSet<ClassInfo> _seededListClasses = new();
    // [Serializable] classes reached through serialized fields (closed generics such as UnityEvent<A, B>
    // included). Unity's deserializer constructs them with their parameterless constructor, which no IL
    // may call (only the engine news a UnityEvent<Node, Node>), so AdditionalRootMethods roots it.
    private readonly HashSet<ClassInfo> _serializedFieldClasses = new();
    private readonly List<ClassInfo> _seededInvokableCalls = new();
    // Where the typed invokers go as their own translation units (generated_radinv_<n>.cpp, which every
    // build globs with generated*.cpp); null keeps them in generated.cpp. A game has tens of thousands, and
    // in the one data unit they were most of its compile time, which nothing could run in parallel.
    private readonly string? _invokerUnitDir;
    private static readonly int InvokersPerUnit =
        int.TryParse(Environment.GetEnvironmentVariable("RADICAL_DN2CPP_INVOKERS_PER_UNIT"), out int invPerUnit) && invPerUnit > 0
            ? invPerUnit : 3000;
    // With units (_invokerUnitDir set), the class, field and method tables go into generated_radmeta_<n>.cpp too:
    // in generated.cpp they were most of its compile time, the one unit that runs alone at the end. A class goes
    // to the unit its name hashes to and its tables are named after it, not after a running count, so a change
    // to one class rewrites its own unit and leaves the others as they were (the build's object cache keeps them).
    private static readonly int ClassesPerMetadataUnit =
        int.TryParse(Environment.GetEnvironmentVariable("RADICAL_DN2CPP_CLASSES_PER_META_UNIT"), out int clsPerUnit) && clsPerUnit > 0
            ? clsPerUnit : 300;

    // A stable 64-bit id for a key, as 16 hex digits; a bucket in [0, n) for it.
    internal static string StableId(string key)
    {
        byte[] h = System.Security.Cryptography.SHA256.HashData(Encoding.UTF8.GetBytes(key));
        return Convert.ToHexString(h, 0, 8).ToLowerInvariant();
    }

    private static int Bucket(string key, int n)
    {
        if (n <= 1) return 0;
        byte[] h = System.Security.Cryptography.SHA256.HashData(Encoding.UTF8.GetBytes(key));
        return (int)(BitConverter.ToUInt32(h, 8) % (uint)n);
    }

    // Unit counts are powers of two, so a game's units only reshuffle when it doubles or halves.
    private static int UnitCount(int items, int perUnit)
    {
        int want = items <= 0 ? 1 : (items - 1) / perUnit + 1, n = 1;
        while (n < want) n <<= 1;
        return n;
    }

    private Compilation? _compilation;

    public RadicalBackend(
        bool rootAllAppMethods = true,
        IEnumerable<string>? rootAssemblies = null,
        IEnumerable<string>? preserveListPaths = null,
        bool trimEngineMetadata = false,
        string? invokerUnitDir = null,
        bool stripUiToolkit = false,
        IEnumerable<(string Assembly, string Type)>? persistentCallArgTypes = null,
        IEnumerable<string>? dataEngineClasses = null)
    {
        if (dataEngineClasses is not null)
            foreach (string n in dataEngineClasses)
                if (!string.IsNullOrWhiteSpace(n)) _dataEngineClasses.Add(n.Trim());
        _rootAllAppMethods = rootAllAppMethods;
        _invokerUnitDir = invokerUnitDir;
        _trimEngineMetadata = trimEngineMetadata;
        _stripUiToolkit = stripUiToolkit;
        _persistentCallArgTypes = persistentCallArgTypes?.ToList();
        if (rootAssemblies is not null)
        {
            foreach (string raw in rootAssemblies)
            {
                string trimmed = raw.Trim();
                if (trimmed.EndsWith(".dll", StringComparison.OrdinalIgnoreCase))
                    trimmed = trimmed[..^4];
                if (!string.IsNullOrEmpty(trimmed))
                    _rootAssemblies.Add(trimmed);
            }
        }
        if (preserveListPaths is not null)
        {
            foreach (string path in preserveListPaths)
                LoadPreserveList(path);
        }
    }

    private void LoadPreserveList(string path) => ParsePreserveLines(File.ReadLines(path), _preserveRules, _preserveGlobalMessages);

    private static List<PreserveRule> ParseEngineCalledRules()
    {
        var rules = new List<PreserveRule>();
        ParsePreserveLines(EngineCalledMethods.Lines, rules, new HashSet<string>(StringComparer.Ordinal));
        return rules;
    }

    private static void ParsePreserveLines(IEnumerable<string> lines, List<PreserveRule> rules, HashSet<string> globalMessages)
    {
        foreach (string rawLine in lines)
        {
            string line = rawLine.Trim();
            if (string.IsNullOrEmpty(line) || line.StartsWith('#'))
                continue;
            string? asmFilter = null;
            int tabIdx = line.IndexOf('\t');
            if (tabIdx > 0)
            {
                asmFilter = NormalizeAssemblyName(line[..tabIdx]);
                line = line[(tabIdx + 1)..].Trim();
            }
            else if (line.StartsWith('['))
            {
                int close = line.IndexOf(']');
                if (close > 1)
                {
                    asmFilter = NormalizeAssemblyName(line[1..close]);
                    line = line[(close + 1)..].Trim();
                }
            }
            if (string.IsNullOrEmpty(line))
                continue;

            if (line.StartsWith("::", StringComparison.Ordinal))
            {
                string msgName = line[2..].Trim();
                if (!string.IsNullOrEmpty(msgName))
                    globalMessages.Add(msgName);
                continue;
            }

            int sep = line.IndexOf("::", StringComparison.Ordinal);
            if (sep < 0)
            {
                string typeName = NormalizeTypeName(line);
                rules.Add(new PreserveRule(asmFilter, typeName, null, null, AllMethods: true));
            }
            else
            {
                string typeName = NormalizeTypeName(line[..sep].Trim());
                string member = line[(sep + 2)..].Trim();
                if (string.IsNullOrEmpty(typeName) || string.IsNullOrEmpty(member))
                    continue;
                if (member == "*")
                {
                    rules.Add(new PreserveRule(asmFilter, typeName, null, null, AllMethods: true));
                }
                else if (member.Contains('('))
                {
                    string normSig = typeName + "::" + member.Replace('+', '/');
                    string mName = member[..member.IndexOf('(')];
                    rules.Add(new PreserveRule(asmFilter, typeName, mName, normSig, AllMethods: false));
                }
                else
                {
                    rules.Add(new PreserveRule(asmFilter, typeName, member, null, AllMethods: false));
                }
            }
        }
    }

    private static string NormalizeAssemblyName(string raw)
    {
        string s = raw.Trim();
        if (s.EndsWith(".dll", StringComparison.OrdinalIgnoreCase))
            s = s[..^4];
        return s;
    }

    private static string NormalizeTypeName(string raw) => raw.Trim().Replace('+', '/');

    internal static bool IsCoreUnityEngineModule(string? asmName)
    {
        if (string.IsNullOrEmpty(asmName)) return false;
        if (asmName.Equals("UnityEngine", StringComparison.OrdinalIgnoreCase)) return true;
        return asmName.StartsWith("UnityEngine.", StringComparison.OrdinalIgnoreCase)
            && asmName.EndsWith("Module", StringComparison.OrdinalIgnoreCase);
    }

    private bool IsRootAssembly(Compilation c, ClassInfo cls)
        => cls.Module == c.AppModule
           || _rootAssemblies.Contains(cls.Module.AssemblyName ?? "");

    private bool IsClassPreserved(ClassInfo cls)
    {
        if (_preserveRules.Count == 0) return false;
        string clsName = s_ruleNames.GetOrAdd(cls, Il2CppNameOf);
        string asmName = cls.Module.AssemblyName ?? "";
        foreach (var r in _preserveRules)
        {
            if (r.Assembly is not null && !r.Assembly.Equals(asmName, StringComparison.OrdinalIgnoreCase))
                continue;
            if (r.TypeName.Equals(clsName, StringComparison.Ordinal))
                return true;
        }
        return false;
    }

    private bool IsMethodPreserved(ClassInfo cls, MethodInfo m) => MatchesRules(_preserveRules, cls, m);

    private static bool IsEngineCalled(ClassInfo cls, MethodInfo m) => MatchesRules(s_engineCalledRules, cls, m);

    // Named explicitly by a port's preserve list or the engine's list.
    private bool IsNamedByRule(ClassInfo cls, MethodInfo m) => IsMethodPreserved(cls, m) || IsEngineCalled(cls, m);

    private static bool HasNativeCodeAttribute(MethodInfo m)
        => m.HasMethodAttribute("UnityEngine.Scripting.RequiredByNativeCodeAttribute")
           || m.HasMethodAttribute("UnityEngine.Scripting.UsedByNativeCodeAttribute");

    // Methods something outside IL calls by name: a port's preserve list, Radical's own (EngineCalledMethods), and the
    // native-code hooks of game classes and of the engine classes they extend. Rooted in AdditionalRootMethods, and
    // their rows survive --trim-reflection.
    private bool KeptByName(ClassInfo cls, MethodInfo m)
        => IsMethodPreserved(cls, m)
           || IsEngineCalled(cls, m)
           || (HasNativeCodeAttribute(m) && (!IsCoreUnityEngineModule(cls.Module.AssemblyName) || _extendedEngineBases.Contains(cls)))
           // Unity's deserializer calls these on every serialized object, engine classes included (UnityEventBase,
           // PersistentCall, ArgumentCache); runtime/assets/managed_fields.cpp does it by name.
           || (IsSerializationCallbackMethod(m) && ImplementsInterface(cls, "UnityEngine.ISerializationCallbackReceiver"));

    private static readonly System.Collections.Concurrent.ConcurrentDictionary<ClassInfo, string> s_ruleNames = new();

    private static bool MatchesRules(List<PreserveRule> rules, ClassInfo cls, MethodInfo m)
    {
        if (rules.Count == 0) return false;
        string clsName = s_ruleNames.GetOrAdd(cls, Il2CppNameOf);
        string asmName = cls.Module.AssemblyName ?? "";
        string? fullSig = null;
        foreach (var r in rules)
        {
            if (r.Assembly is not null && !r.Assembly.Equals(asmName, StringComparison.OrdinalIgnoreCase))
                continue;
            if (!r.TypeName.Equals(clsName, StringComparison.Ordinal))
                continue;
            if (r.AllMethods)
                return true;
            if (r.FullSignature is not null)
            {
                fullSig ??= RadicalCallIntrinsics.IcallFullName(m);
                if (r.FullSignature.Equals(fullSig, StringComparison.Ordinal))
                    return true;
            }
            else if (r.MethodName is not null && r.MethodName.Equals(m.Name, StringComparison.Ordinal))
            {
                return true;
            }
        }
        return false;
    }

    private static bool ImplementsInterface(ClassInfo cls, string interfaceFullName)
    {
        var visited = new HashSet<ClassInfo>();
        var stack = new Stack<ClassInfo>();
        for (ClassInfo? cur = cls; cur is not null; cur = cur.BaseClass)
        {
            foreach (string ext in cur.ExternalInterfaceNames)
            {
                if (ext == interfaceFullName) return true;
            }
            foreach (var itf in cur.Interfaces)
            {
                if (visited.Add(itf)) stack.Push(itf);
            }
        }
        while (stack.Count > 0)
        {
            var cur = stack.Pop();
            if (cur.FullName == interfaceFullName) return true;
            foreach (string ext in cur.ExternalInterfaceNames)
            {
                if (ext == interfaceFullName) return true;
            }
            foreach (var parent in cur.Interfaces)
            {
                if (visited.Add(parent)) stack.Push(parent);
            }
        }
        return false;
    }

    private static bool IsInOutermostNamespace(ClassInfo cls, string nsPrefix)
    {
        if ((cls.Namespace ?? "").StartsWith(nsPrefix, StringComparison.Ordinal))
            return true;
        if (cls.Handle.IsNil) return false;
        var reader = cls.Module.Reader;
        var h = cls.Handle;
        while (true)
        {
            var td = reader.GetTypeDefinition(h);
            var decl = td.GetDeclaringType();
            if (decl.IsNil)
                return reader.GetString(td.Namespace).StartsWith(nsPrefix, StringComparison.Ordinal);
            h = decl;
        }
    }

    private bool IsStrippedUiToolkitClass(ClassInfo cls)
    {
        if (!_stripUiToolkit) return false;
        string asm = cls.Module.AssemblyName ?? "";
        if (asm.Equals("UnityEngine.UIElementsModule", StringComparison.OrdinalIgnoreCase))
            return true;
        if (asm.Equals("UnityEngine.UI", StringComparison.OrdinalIgnoreCase))
            return IsInOutermostNamespace(cls, "UnityEngine.UIElements");
        return false;
    }

    public bool KeepReflectionMetadata(ClassInfo cls)
    {
        if (IsOpenGenericClass(cls) || IsStrippedUiToolkitClass(cls)) return false;
        string asmName = cls.Module.AssemblyName ?? "";
        if (RadicalCallIntrinsics.IsCoreLibOrBcl(asmName) || IsCoreUnityEngineModule(asmName))
            return false;
        return InheritsFrom(cls, "UnityEngine.Object") || IsClassPreserved(cls);
    }

    private static readonly (string Type, string Method)[] s_uiToolkitBridgeCuts =
    {
        ("UnityEngine.UIElements.UIToolkitInteroperabilityBridge", "OnEnable"),
        ("UnityEngine.UIElements.UIToolkitInteroperabilityBridge", "OnDisable"),
        ("UnityEngine.UIElements.UIToolkitInteroperabilityBridge", "Start"),
        ("UnityEngine.UIElements.UIToolkitInteroperabilityBridge", "Update"),
        ("UnityEngine.UIElements.UIToolkitInteroperabilityBridge", "Apply"),
        ("UnityEngine.UIElements.UIToolkitInteroperabilityBridge", "ApplyOverrideUIToolkitEvents"),
        ("UnityEngine.UIElements.UIToolkitInteroperabilityBridge", "ApplyCameraProperties"),
        ("UnityEngine.UIElements.UIToolkitInteroperabilityBridge", "ApplyOtherProperties"),
        ("UnityEngine.UIElements.UIToolkitInteroperabilityBridge", "UpdatePanelTracking"),
        ("UnityEngine.UIElements.UIToolkitInteroperabilityBridge", "UpdatePanelGameObjects"),
        ("UnityEngine.UIElements.UIToolkitInteroperabilityBridge", "UpdatePanelGameObject"),
        ("UnityEngine.UIElements.UIToolkitInteroperabilityBridge", "CreatePanelGameObject"),
        ("UnityEngine.UIElements.UIToolkitInteroperabilityBridge", "DestroyPanelGameObject"),
        ("UnityEngine.UIElements.UIToolkitInteroperabilityBridge", "CreateWorldSpacePanelGameObject"),
        ("UnityEngine.UIElements.UIToolkitInteroperabilityBridge", "DestroyWorldSpacePanelGameObject"),
        ("UnityEngine.UIElements.UIToolkitInteroperabilityBridge", "StartTrackingUIToolkitPanels"),
        ("UnityEngine.UIElements.UIToolkitInteroperabilityBridge", "StopTrackingUIToolkitPanels"),
        ("UnityEngine.UIElements.UIToolkitInteroperabilityBridge", "get_overrideUIToolkitEvents"),
        ("UnityEngine.UIElements.UIToolkitInteroperabilityBridge", "set_overrideUIToolkitEvents"),
        ("UnityEngine.UIElements.UIToolkitInteroperabilityBridge", "set_handlerTypes"),
        ("UnityEngine.UIElements.UIToolkitInteroperabilityBridge", "set_eventSystem"),
        ("UnityEngine.UIElements.UIToolkitInteroperabilityBridge", "get_shouldTrackPanels"),
        ("UnityEngine.UIElements.UIToolkitInteroperabilityBridge", "get_worldPickingMaxDistance"),
        ("UnityEngine.UIElements.UIToolkitInteroperabilityBridge", "get_worldPickingLayers"),
        ("UnityEngine.EventSystems.EventSystem", "SetUITookitEventSystemOverride"),
        ("UnityEngine.EventSystems.EventSystem", "get_isOverridingUIToolkitEvents"),
    };

    // Always cut. System.Xml's URL resolver fetches a non-file URI (an external DTD or entity over http) through
    // HttpClient, so any game that reads XML (XmlReader.Create, XmlSerializer, XmlDocument.Load) reaches the whole HTTP
    // stack, which a Radical build doesn't carry: dn2cpp refuses it without its DnHttp transport, and a game's data
    // never names a web URI. Cut, an http URI in XML fails where it is fetched (null stream); file URIs and XML read
    // from strings and streams are unaffected.
    private static readonly (string Type, string Method)[] s_alwaysCuts =
    {
        ("System.Xml.XmlDownloadManager", "GetNonFileStreamAsync"),
    };

    public IEnumerable<(string Type, string Method)> AdditionalBoundedMethods
        => _stripUiToolkit ? s_alwaysCuts.Concat(s_uiToolkitBridgeCuts) : s_alwaysCuts;

    private static bool IsRuntimeDispatchInterfaceName(string fullName)
    {
        if (fullName == "UnityEngine.ISerializationCallbackReceiver"
            || fullName == "System.IDisposable"
            || fullName == "System.ICloneable"
            || fullName.StartsWith("System.IEquatable", StringComparison.Ordinal)
            || fullName.StartsWith("System.IComparable", StringComparison.Ordinal))
            return false;
        return true;
    }

    private static bool HasRuntimeDispatchInterface(ClassInfo cls)
    {
        for (ClassInfo? cur = cls; cur is not null; cur = cur.BaseClass)
        {
            foreach (var itf in cur.Interfaces)
                if (IsRuntimeDispatchInterfaceName(itf.FullName)) return true;
            foreach (string ext in cur.ExternalInterfaceNames)
                if (IsRuntimeDispatchInterfaceName(ext)) return true;
        }
        return false;
    }

    private static bool IsCompilerGeneratedOrStateMachine(ClassInfo cls)
    {
        if (cls.Name.Contains('<') || cls.FullName.Contains('<'))
            return true;
        return ImplementsInterface(cls, "System.Runtime.CompilerServices.IAsyncStateMachine");
    }

    private static bool IsSerializationCallbackMethod(MethodInfo m)
        => m.Name == "OnBeforeSerialize"
           || m.Name == "OnAfterDeserialize"
           || m.Name == "UnityEngine.ISerializationCallbackReceiver.OnBeforeSerialize"
           || m.Name == "UnityEngine.ISerializationCallbackReceiver.OnAfterDeserialize";

    private static bool HasRuntimeInitializeOnLoadMethod(MethodInfo m)
        => m.HasMethodAttribute("UnityEngine.RuntimeInitializeOnLoadMethodAttribute");

    public string RuntimeHeader => "dn2cpp_radical.h";

    public ICallIntrinsics CallIntrinsics => _callIntrinsics;

    public bool ShouldSkipMethodBody(ClassInfo cls, MethodInfo m)
        => RadicalCallIntrinsics.IsRadicalInternalCall(cls, m);

    private static bool IsOpenGenericClass(ClassInfo cls)
        => (cls.GenericArity > 0 && cls.Context.TypeArgs.Length != cls.GenericArity)
           || Compilation.ContainsGenericVar(cls)
           || cls.Context.TypeArgs.Any(Compilation.ContainsCanonAny);

    private static bool IsClosedGenericClass(ClassInfo cls)
        => cls.Context.TypeArgs.Length > 0 && !IsOpenGenericClass(cls);

    private static string MetadataNameOf(ClassInfo cls)
    {
        if (!cls.Handle.IsNil && cls.Context.TypeArgs.Length > 0)
            return cls.Module.Reader.GetString(cls.Module.Reader.GetTypeDefinition(cls.Handle).Name);
        return cls.Name;
    }

    private static bool IsClosedGenericList(ClassInfo cls)
        => IsClosedGenericClass(cls)
           && cls.Context.TypeArgs.Length == 1
           && cls.Namespace == "System.Collections.Generic"
           && MetadataNameOf(cls) == "List`1";

    private static bool IsOpenGenericMethod(MethodInfo m)
    {
        if (IsOpenGenericClass(m.DeclaringClass))
            return true;
        int arity = !m.Handle.IsNil
            ? m.Module.Reader.GetMethodDefinition(m.Handle).GetGenericParameters().Count
            : 0;
        if (arity > 0 && m.Context.MethodArgs.Length != arity)
            return true;
        return m.Context.MethodArgs.Any(a => Compilation.ContainsGenericVar(a) || Compilation.ContainsCanonAny(a));
    }

    private static bool IsSerializableType(ClassInfo cls)
        => !cls.Handle.IsNil && ((uint)cls.Module.Reader.GetTypeDefinition(cls.Handle).Attributes & 0x2000u) != 0;

    private static bool IsExtraSerializableCoreType(ClassInfo cls)
    {
        if (cls.IsEnum) return true;
        if (!IsSerializableType(cls)) return false;
        string metaName = MetadataNameOf(cls);
        if (cls.Namespace == "System")
        {
            return metaName == "Guid"
                || metaName == "Version"
                || metaName == "Nullable`1"
                || metaName.StartsWith("Tuple`", StringComparison.Ordinal)
                || metaName.StartsWith("ValueTuple`", StringComparison.Ordinal);
        }
        if (cls.Namespace == "System.Collections.Generic")
        {
            return metaName == "KeyValuePair`2";
        }
        return false;
    }

    private static TypeDesc UnwrapArrays(TypeDesc td)
    {
        while ((td.Kind == TypeKind.SZArray || td.Kind == TypeKind.MDArray) && td.Element is not null)
            td = td.Element;
        return td;
    }

    private static bool InheritsFrom(ClassInfo cls, string baseFullName)
    {
        for (ClassInfo? cur = cls; cur is not null; cur = cur.BaseClass)
        {
            if (cur.FullName == baseFullName) return true;
        }
        return false;
    }

    // A persistent UnityEvent listener with an object argument runs through
    // CachedInvokableCall<T>, T the argument's serialized type, which PersistentCall.GetObjectCall
    // makes with MakeGenericType: no IL names the instantiation. The editor sets T to the parameter
    // type of the listener, a one-parameter method (instance or static, any accessibility, as
    // UnityEventBase.GetValidMethodInfo finds it) of the target's class, a UnityEngine.Object. So
    // every UnityEngine.Object type such a method takes gets its instantiation: nested and closed
    // generic types too, and UnityEngine.Object itself, the fallback for a type name that doesn't
    // resolve. Nothing that can't be a UnityEngine.Object is instantiated.
    private IEnumerable<ClassInfo> PersistentObjectCallClasses(Compilation c)
    {
        var core = c.Modules.FirstOrDefault(m => m.AssemblyName == "UnityEngine.CoreModule");
        if (core is null) yield break;
        TypeDefinitionHandle template = default;
        foreach (var h in core.GenericTemplates)
        {
            var td = core.Reader.GetTypeDefinition(h);
            if (core.Reader.GetString(td.Namespace) == "UnityEngine.Events"
                && core.Reader.GetString(td.Name) == "CachedInvokableCall`1")
            {
                template = h;
                break;
            }
        }
        if (template.IsNil) yield break;

        // When --persistent-calls is supplied with a populated TSV (with column 5 arg_types), instantiate
        // CachedInvokableCall<T> for UnityEngine.Object (the fallback) plus every UnityEngine.Object argument type
        // named in the game's serialized calls (regardless of which UnityEngine.*Module or game assembly declares it).
        // Without --persistent-calls, or when the TSV is empty / omits column 5 for Object-mode calls, fall back to
        // scanning single-parameter method signatures on app and core classes.
        var argTypes = new List<ClassInfo>();
        var seen = new HashSet<ClassInfo>();
        if (c.FindClassByFullName("UnityEngine.Object") is { } unityObject && seen.Add(unityObject))
            argTypes.Add(unityObject);
        if (_persistentCallArgTypes is not null)
        {
            var byName = new Dictionary<string, List<ClassInfo>>(StringComparer.Ordinal);
            foreach (var cls in c.Classes)
            {
                if (cls.IsInterface || cls.IsValueType || IsOpenGenericClass(cls) || IsStrippedUiToolkitClass(cls))
                    continue;
                if (!InheritsFrom(cls, "UnityEngine.Object"))
                    continue;
                string clrName = ClrFullNameOf(cls);
                if (!byName.TryGetValue(clrName, out var list))
                    byName[clrName] = list = new List<ClassInfo>();
                list.Add(cls);
                if (cls.FullName != clrName)
                {
                    if (!byName.TryGetValue(cls.FullName, out var list2))
                        byName[cls.FullName] = list2 = new List<ClassInfo>();
                    list2.Add(cls);
                }
            }
            foreach (var (asm, typeName) in _persistentCallArgTypes)
            {
                string lookup = typeName.Replace('/', '+');
                if (!byName.TryGetValue(lookup, out var list) || list.Count == 0)
                    continue;
                var match = !string.IsNullOrEmpty(asm)
                    ? list.FirstOrDefault(x => string.Equals(x.Module.AssemblyName, asm, StringComparison.OrdinalIgnoreCase)) ?? list[0]
                    : list[0];
                if (seen.Add(match))
                    argTypes.Add(match);
            }
        }
        else
        {
            // The methods' signatures are read raw and their types resolved by metadata identity: decoding
            // them (EnsureMembers) would instantiate every generic they name, and root-all would then root
            // those instantiations.
            var scan = new ParameterScan(c);
            foreach (var cls in c.Classes.ToList())
            {
                if (cls.Handle.IsNil || cls.IsInterface || cls.Context.TypeArgs.Length > 0) continue;
                string asmName = cls.Module.AssemblyName ?? "";
                if (RadicalCallIntrinsics.IsCoreLibOrBcl(asmName)) continue;
                if (IsStrippedUiToolkitClass(cls)) continue;
                // Among UnityEngine.*Module assemblies, only scan core runtime classes rather than pulling
                // in unused modules (UIElements, Terrain, VFX, XR) via CachedInvokableCall<T>.
                if (IsCoreUnityEngineModule(asmName)
                    && !s_unityEngineCoreClasses.Contains(cls.FullName)
                    && !s_engineLookupClasses.Contains(cls.FullName)
                    && !_dataEngineClasses.Contains(cls.FullName))
                    continue;
                if (!InheritsFrom(cls, "UnityEngine.Object")) continue;
                var reader = cls.Module.Reader;
                foreach (var mh in reader.GetTypeDefinition(cls.Handle).GetMethods())
                {
                    if (scan.UnityObjectParameter(cls.Module, reader.GetMethodDefinition(mh)) is { } arg
                        && !IsStrippedUiToolkitClass(arg) && seen.Add(arg))
                        argTypes.Add(arg);
                }
            }
        }
        foreach (var arg in argTypes)
        {
            var spec = c.Instantiate(core, template, new[] { TypeDesc.MakeClass(arg) });
            c.EnsureCompleted(spec);
            yield return spec;
        }
    }

    // A signature type as metadata names it: a class, open template or primitive (Desc), or a generic
    // instance (Template with Args). Null for anything else (arrays, pointers, type parameters).
    private sealed record SigType(TypeDesc? Desc, TypeDesc? Template = null, SigType?[]? Args = null);

    private sealed class ParameterScan : ISignatureTypeProvider<SigType?, object?>
    {
        private readonly Compilation _c;
        private readonly Dictionary<MetadataReader, Module> _modules = new();
        private readonly Dictionary<(Module, TypeDefinitionHandle), bool> _templateIsObject = new();

        public ParameterScan(Compilation c)
        {
            _c = c;
            foreach (var m in c.Modules)
                _modules.TryAdd(m.Reader, m);
        }

        // The UnityEngine.Object class that a non-generic method's only parameter is, or null. A closed
        // generic parameter type is instantiated here, and only when its definition derives from
        // UnityEngine.Object.
        public ClassInfo? UnityObjectParameter(Module module, MethodDefinition md)
        {
            var blob = module.Reader.GetBlobReader(md.Signature);
            var header = blob.ReadSignatureHeader();
            if (header.Kind != SignatureKind.Method || header.IsGeneric) return null;
            blob.Reset();
            var sig = new SignatureDecoder<SigType?, object?>(this, module.Reader, null).DecodeMethodSignature(ref blob);
            if (sig.ParameterTypes.Length != 1 || sig.ParameterTypes[0] is not { } p) return null;
            ClassInfo? cls = p.Template is { } t ? Instance(t, p.Args!)
                : p.Desc is { Kind: TypeKind.Class } d ? d.Class : null;
            if (cls is null || cls.IsInterface || cls.IsValueType) return null;
            return InheritsFrom(cls, "UnityEngine.Object") ? cls : null;
        }

        private ClassInfo? Instance(TypeDesc template, SigType?[] args)
        {
            var module = template.TemplateModule!;
            if (!TemplateIsObject(module, template.TemplateHandle)) return null;
            var descs = new TypeDesc[args.Length];
            for (int i = 0; i < args.Length; i++)
            {
                if (args[i] is not { } a) return null;
                // An argument that is itself a generic instance would be instantiated whatever it
                // derives from: left out.
                if (a.Template is not null) return null;
                if (a.Desc is { Kind: TypeKind.Class or TypeKind.Primitive } d) descs[i] = d;
                else return null;
            }
            var spec = _c.Instantiate(module, template.TemplateHandle, descs);
            _c.EnsureCompleted(spec);  // its base chain, for the UnityEngine.Object test
            return spec;
        }

        // Whether an open generic definition's base chain reaches UnityEngine.Object, read from
        // metadata without instantiating anything.
        private bool TemplateIsObject(Module module, TypeDefinitionHandle handle)
        {
            if (_templateIsObject.TryGetValue((module, handle), out bool known)) return known;
            _templateIsObject[(module, handle)] = false;  // a cycle in broken metadata ends here
            bool result = false;
            var baseHandle = module.Reader.GetTypeDefinition(handle).BaseType;
            if (!baseHandle.IsNil && BaseDefinition(module, baseHandle) is { } b)
            {
                result = b.Desc is { Kind: TypeKind.Class } d ? InheritsFrom(d.Class!, "UnityEngine.Object")
                    : b.Template is { } t && TemplateIsObject(t.TemplateModule!, t.TemplateHandle);
            }
            _templateIsObject[(module, handle)] = result;
            return result;
        }

        // A base type's definition: a class (Desc) or, for a generic base, its open template (Template).
        private SigType? BaseDefinition(Module module, EntityHandle baseHandle)
        {
            switch (baseHandle.Kind)
            {
                case HandleKind.TypeDefinition:
                    return Definition(module, (TypeDefinitionHandle)baseHandle);
                case HandleKind.TypeReference:
                    return _c.ResolveTypeRef(module, (TypeReferenceHandle)baseHandle) is { } r ? AsSigType(r) : null;
                case HandleKind.TypeSpecification:
                    var spec = module.Reader.GetTypeSpecification((TypeSpecificationHandle)baseHandle)
                        .DecodeSignature(this, null);
                    return spec?.Template is { } t ? new SigType(null, t) : spec;
                default:
                    return null;
            }
        }

        private static SigType AsSigType(TypeDesc d) =>
            d.Kind == TypeKind.Template ? new SigType(null, d) : new SigType(d);

        private static SigType? Definition(Module module, TypeDefinitionHandle h)
        {
            if (module.ClassMap.TryGetValue(h, out var cls)) return new SigType(TypeDesc.MakeClass(cls));
            if (module.GenericTemplates.Contains(h)) return new SigType(null, TypeDesc.MakeTemplate(module, h));
            return null;
        }

        public SigType? GetTypeFromDefinition(MetadataReader reader, TypeDefinitionHandle handle, byte rawTypeKind) =>
            _modules.TryGetValue(reader, out var m) ? Definition(m, handle) : null;

        public SigType? GetTypeFromReference(MetadataReader reader, TypeReferenceHandle handle, byte rawTypeKind) =>
            _modules.TryGetValue(reader, out var m) && _c.ResolveTypeRef(m, handle) is { } r ? AsSigType(r) : null;

        public SigType? GetGenericInstantiation(SigType? genericType, System.Collections.Immutable.ImmutableArray<SigType?> typeArguments) =>
            genericType is { Template: { } t, Args: null } ? new SigType(null, t, typeArguments.ToArray()) : null;

        public SigType? GetTypeFromSpecification(MetadataReader reader, object? genericContext, TypeSpecificationHandle handle, byte rawTypeKind) =>
            reader.GetTypeSpecification(handle).DecodeSignature(this, genericContext);

        public SigType? GetPrimitiveType(PrimitiveTypeCode typeCode) => new(TypeDesc.MakePrimitive(typeCode));
        public SigType? GetModifiedType(SigType? modifier, SigType? unmodifiedType, bool isRequired) => unmodifiedType;
        public SigType? GetSZArrayType(SigType? elementType) => null;
        public SigType? GetArrayType(SigType? elementType, ArrayShape shape) => null;
        public SigType? GetByReferenceType(SigType? elementType) => null;
        public SigType? GetPointerType(SigType? elementType) => null;
        public SigType? GetPinnedType(SigType? elementType) => null;
        public SigType? GetGenericMethodParameter(object? genericContext, int index) => null;
        public SigType? GetGenericTypeParameter(object? genericContext, int index) => null;
        public SigType? GetFunctionPointerType(MethodSignature<SigType?> signature) => null;
    }

    public IEnumerable<ClassInfo> ExternallyAllocatedClasses(Compilation c)
    {
        _compilation = c;
        _seededClasses.Clear();
        _seededListClasses.Clear();
        _serializedFieldClasses.Clear();
        _seededInvokableCalls.Clear();
        foreach (var call in PersistentObjectCallClasses(c))
        {
            _seededInvokableCalls.Add(call);
            yield return call;
        }
        var yielded = new HashSet<ClassInfo>();
        var worklist = new Queue<ClassInfo>();
        foreach (var cls in c.Classes.ToList())
        {
            if (IsOpenGenericClass(cls) || cls.IsInterface) continue;
            string asmName = cls.Module.AssemblyName ?? "";
            if (RadicalCallIntrinsics.IsCoreLibOrBcl(asmName))
            {
                // SerializationException for MS-NRBF; ExecutionEngineException is what il2cpp_runtime_invoke raises
                // for a method without an invoker (both handed to the bridge in the module registration).
                if ((cls.FullName == "System.Runtime.Serialization.SerializationException"
                     || cls.FullName == "System.ExecutionEngineException") && yielded.Add(cls))
                    yield return cls;
                continue;
            }

            if (IsStrippedUiToolkitClass(cls)) continue;
            bool isCoreUnity = IsCoreUnityEngineModule(asmName);
            bool isUnityCore = s_unityEngineCoreClasses.Contains(cls.FullName) || _dataEngineClasses.Contains(cls.FullName);
            bool isRootAsm = IsRootAssembly(c, cls);
            bool isPreserved = IsClassPreserved(cls);
            bool isGameScript = !isCoreUnity && (
                InheritsFrom(cls, "UnityEngine.MonoBehaviour")
                || InheritsFrom(cls, "UnityEngine.ScriptableObject")
                || InheritsFrom(cls, "UnityEngine.StateMachineBehaviour")
                || InheritsFrom(cls, "UnityEngine.Playables.PlayableBehaviour")
                || InheritsFrom(cls, "UnityEngine.Playables.PlayableAsset")
                || (!cls.IsAbstract && !cls.IsValueType && ImplementsInterface(cls, "UnityEngine.ISerializationCallbackReceiver"))
                || (_rootAllAppMethods && isRootAsm && !cls.IsAbstract)
                || (!cls.IsAbstract && !cls.IsValueType && IsSerializableType(cls))
                || (!cls.IsAbstract && !cls.IsValueType && isPreserved));

            // Engine objects the player creates (a CanvasGroup from GetComponent) never run a
            // newobj, yet managed code dispatches through their interfaces: Graphic.Raycast calls
            // ICanvasRaycastFilter.IsRaycastLocationValid on every filter up the hierarchy.
            // Ignore serialization/value interfaces (ISerializationCallbackReceiver, IDisposable, etc.)
            // so unused Unity modules (UIElements, Terrain, ...) aren't pulled in solely for those.
            bool isEngineObjectWithInterfaces = isCoreUnity && !cls.IsAbstract && !cls.IsValueType
                && InheritsFrom(cls, "UnityEngine.Object") && HasRuntimeDispatchInterface(cls);

            if (isUnityCore || isGameScript || isEngineObjectWithInterfaces)
            {
                _seededClasses.Add(cls);
                if (yielded.Add(cls))
                {
                    worklist.Enqueue(cls);
                    yield return cls;
                }
            }
        }
        // Transitively root serialized List<T> and [Serializable] field types referenced by game scripts
        // (including fields declared on abstract/concrete base classes) so dn2cpp emits their struct layouts,
        // TypeInfos, and allocation/constructor roots even if C# never explicitly calls `new`, without rooting
        // unrelated CoreLib/BCL List<T> specializations (e.g. System.Net.Http internals).
        var scanned = new HashSet<ClassInfo>();
        var extraYield = new Queue<ClassInfo>();
        // `serialized`: the field holding this type is one Unity serializes, so the deserializer constructs
        // the type's instances itself.
        void EnqueueTypeArg(TypeDesc td, bool serialized)
        {
            var u = UnwrapArrays(td);
            if (u.Kind != TypeKind.Class || u.Class is not { } uc || IsOpenGenericClass(uc) || uc.IsInterface)
                return;
            if (IsClosedGenericList(uc))
            {
                _seededListClasses.Add(uc);
                if (yielded.Add(uc))
                    extraYield.Enqueue(uc);
                EnqueueTypeArg(uc.Context.TypeArgs[0], serialized);
            }
            else if (!RadicalCallIntrinsics.IsCoreLibOrBcl(uc.Module.AssemblyName ?? "") && IsSerializableType(uc))
            {
                if (serialized && !uc.IsAbstract && !uc.IsValueType) _serializedFieldClasses.Add(uc);
                if (!scanned.Contains(uc)) worklist.Enqueue(uc);
                if (!uc.IsAbstract && !uc.IsValueType && yielded.Add(uc))
                    extraYield.Enqueue(uc);
            }
            else if (IsExtraSerializableCoreType(uc) && uc.Context.TypeArgs.Length > 0)
            {
                foreach (var arg in uc.Context.TypeArgs)
                    EnqueueTypeArg(arg, serialized);
            }
        }
        while (worklist.Count > 0 || extraYield.Count > 0)
        {
            while (extraYield.Count > 0)
                yield return extraYield.Dequeue();
            if (worklist.Count == 0) break;
            var cur = worklist.Dequeue();
            for (ClassInfo? walk = cur; walk is not null; walk = walk.BaseClass)
            {
                if (IsOpenGenericClass(walk) || walk.IsInterface) break;
                if (RadicalCallIntrinsics.IsCoreLibOrBcl(walk.Module.AssemblyName ?? "")) break;
                if (!scanned.Add(walk)) break;
                foreach (var f in walk.Fields)
                {
                    if (f.IsStatic || f.IsLiteral) continue;
                    EnqueueTypeArg(f.Type, IsUnitySerializedField(f));
                }
            }
        }
    }

    private static MethodInfo? FindStreamSyncOverride(ClassInfo cls, bool read)
    {
        string wanted = read ? "Read" : "Write";
        for (ClassInfo? cur = cls; cur is not null; cur = cur.BaseClass)
        {
            cur.EnsureMembers();
            foreach (var m in cur.Methods)
            {
                if (m.IsStatic || !m.IsVirtual || m.Rva == 0 || m.Name != wanted)
                    continue;
                var ps = m.Signature.ParameterTypes;
                if (ps.Length == 3
                    && ps[0].Kind == TypeKind.SZArray
                    && ps[0].Element is { Kind: TypeKind.Primitive, Primitive: PrimitiveTypeCode.Byte }
                    && ps[1].Kind == TypeKind.Primitive && ps[1].Primitive == PrimitiveTypeCode.Int32
                    && ps[2].Kind == TypeKind.Primitive && ps[2].Primitive == PrimitiveTypeCode.Int32)
                {
                    return m;
                }
            }
        }
        return null;
    }

    public BackendAllocationRoots? AllocatedTypeRoots(Compilation c, ClassInfo allocated)
    {
        if (InheritsFrom(allocated, "System.IO.Stream"))
        {
            var methods = new List<MethodInfo>(2);
            if (FindStreamSyncOverride(allocated, read: true) is { } rm) methods.Add(rm);
            if (FindStreamSyncOverride(allocated, read: false) is { } wm) methods.Add(wm);
            if (methods.Count > 0)
                return new BackendAllocationRoots(methods, Array.Empty<ClassInfo>(), Array.Empty<FieldInfo>());
        }
        return null;
    }

    public IEnumerable<MethodInfo> AdditionalRootMethods(Compilation c)
    {
        _compilation = c;
        // PersistentCall.GetObjectCall finds the (Object, MethodInfo, T) constructor by reflection.
        foreach (var call in _seededInvokableCalls)
        {
            foreach (var m in call.Methods.ToList())
            {
                if (!m.IsStatic && m.Rva != 0)
                    yield return m;
            }
        }
        _extendedEngineBases.Clear();
        foreach (var cls in c.Classes.ToList())
        {
            if (IsOpenGenericClass(cls) || cls.IsInterface) continue;
            string asmName = cls.Module.AssemblyName ?? "";
            if (RadicalCallIntrinsics.IsCoreLibOrBcl(asmName) || IsCoreUnityEngineModule(asmName)) continue;
            for (ClassInfo? b = cls.BaseClass; b is not null; b = b.BaseClass)
                if (IsCoreUnityEngineModule(b.Module.AssemblyName)) _extendedEngineBases.Add(b);
        }
        foreach (var cls in c.Classes.ToList())
        {
            if (IsOpenGenericClass(cls) || cls.IsInterface) continue;
            string asmName = cls.Module.AssemblyName ?? "";
            if (RadicalCallIntrinsics.IsCoreLibOrBcl(asmName))
            {
                foreach (var m in cls.Methods.ToList())
                {
                    if (!IsOpenGenericMethod(m) && m.Rva != 0 && IsNamedByRule(cls, m))
                        yield return m;
                    // What il2cpp_runtime_invoke raises for a method without an invoker: its (string) constructor
                    // roots the class, so its type info is emitted and handed to the bridge.
                    if (cls.FullName == "System.ExecutionEngineException" && m.Name == ".ctor" && m.Rva != 0
                        && m.Signature.ParameterTypes.Length == 1 && m.Signature.ParameterTypes[0].IsString)
                        yield return m;
                }
                if (_seededListClasses.Contains(cls))
                {
                    foreach (var m in cls.Methods.ToList())
                    {
                        if (!IsOpenGenericMethod(m) && m.Rva != 0 && m.Name == ".ctor" && m.Signature.ParameterTypes.Length == 0)
                            yield return m;
                    }
                }
                continue;
            }

            if (IsStrippedUiToolkitClass(cls)) continue;
            bool isCoreUnity = IsCoreUnityEngineModule(asmName);
            bool isMonoBehaviour = !isCoreUnity && InheritsFrom(cls, "UnityEngine.MonoBehaviour");
            bool isScriptableObject = !isCoreUnity && InheritsFrom(cls, "UnityEngine.ScriptableObject");
            bool isStateMachineBehaviour = !isCoreUnity && InheritsFrom(cls, "UnityEngine.StateMachineBehaviour");
            bool isPlayableBehaviour = !isCoreUnity && InheritsFrom(cls, "UnityEngine.Playables.PlayableBehaviour");
            bool isPlayableAsset = !isCoreUnity && InheritsFrom(cls, "UnityEngine.Playables.PlayableAsset");
            bool isSerCallback = !isCoreUnity && ImplementsInterface(cls, "UnityEngine.ISerializationCallbackReceiver");
            bool isRootModule = _rootAllAppMethods && IsRootAssembly(c, cls);
            bool isUnityCore = s_unityEngineCoreClasses.Contains(cls.FullName) || _dataEngineClasses.Contains(cls.FullName);
            bool isPreservedCls = IsClassPreserved(cls);

            foreach (var m in cls.Methods.ToList())
            {
                if (IsOpenGenericMethod(m)) continue;
                // Calls through a managed base slot need a function address even when the
                // override is an icall with no IL. Replay the same lowering as a direct call.
                if (m.IsVirtual && !m.IsAbstract && !m.IsNewSlot && RadicalCallIntrinsics.IsRadicalInternalCall(cls, m))
                {
                    c.NoteCallableBody(m, address: true);
                    continue;
                }
                if (m.Rva == 0) continue;
                if (ShouldSkipMethodBody(cls, m)) continue;
                if (_stripUiToolkit && cls.FullName == "UnityEngine.EventSystems.EventSystem"
                    && (m.Name == "SetUITookitEventSystemOverride" || m.Name == "get_isOverridingUIToolkitEvents"))
                    continue;

                bool isParamlessCtor = m.Name == ".ctor" && m.Signature.ParameterTypes.Length == 0;
                // What the player calls in UnitySynchronizationContext: its installation at start-up, and the
                // posted tasks every frame (Update.ScriptRunDelayedTasks, runtime/player/player_loop.h).
                bool isEngineInit = cls.FullName == "UnityEngine.UnitySynchronizationContext"
                    && (m.Name == "InitializeSynchronizationContext" || m.Name == "ExecuteTasks");
                bool keep = isRootModule
                    || isEngineInit
                    || (isMonoBehaviour && (s_unityMessages.Contains(m.Name) || _preserveGlobalMessages.Contains(m.Name) || isParamlessCtor))
                    || (isScriptableObject && (s_scriptableObjectMessages.Contains(m.Name) || isParamlessCtor))
                    || (isStateMachineBehaviour && (s_stateMachineBehaviourMethods.Contains(m.Name) || isParamlessCtor))
                    || (isPlayableBehaviour && (s_playableBehaviourMethods.Contains(m.Name) || isParamlessCtor))
                    || (isPlayableAsset && (s_playableAssetMethods.Contains(m.Name) || isParamlessCtor))
                    || (isSerCallback && (IsSerializationCallbackMethod(m) || isParamlessCtor))
                    || (!isCoreUnity && HasRuntimeInitializeOnLoadMethod(m))
                    || (isPreservedCls && isParamlessCtor)
                    || KeptByName(cls, m)
                    || (isUnityCore && isParamlessCtor)
                    || (isParamlessCtor && _serializedFieldClasses.Contains(cls));
                if (keep)
                    yield return m;
                // A shared closed generic's constructor runs its owner's body: root that one too.
                if (isParamlessCtor && _serializedFieldClasses.Contains(cls) && SharedOwnerMethod(cls, m) is { } owned
                    && owned.Rva != 0)
                    yield return owned;
            }
        }
    }

    public IEnumerable<ClassInfo> AttributeReadClasses(Compilation c)
    {
        foreach (var cls in c.Classes.ToList())
        {
            if (IsOpenGenericClass(cls)) continue;
            if (IsStrippedUiToolkitClass(cls)) continue;
            string asmName = cls.Module.AssemblyName ?? "";
            if (RadicalCallIntrinsics.IsCoreLibOrBcl(asmName)) continue;
            if (!IsCoreUnityEngineModule(asmName))
                yield return cls;
        }
    }

    private static int Il2CppTypeEnumOf(TypeDesc t)
    {
        if (t.Kind == TypeKind.ByRef && t.Element is not null)
            return Il2CppTypeEnumOf(t.Element);
        if (t.Kind == TypeKind.Pointer) return 0x0f;
        if (t.Kind == TypeKind.SZArray) return 0x1d;
        if (t.Kind == TypeKind.MDArray) return 0x14;
        if (t.Kind == TypeKind.Primitive)
        {
            return t.Primitive switch
            {
                PrimitiveTypeCode.Void => 0x01,
                PrimitiveTypeCode.Boolean => 0x02,
                PrimitiveTypeCode.Char => 0x03,
                PrimitiveTypeCode.SByte => 0x04,
                PrimitiveTypeCode.Byte => 0x05,
                PrimitiveTypeCode.Int16 => 0x06,
                PrimitiveTypeCode.UInt16 => 0x07,
                PrimitiveTypeCode.Int32 => 0x08,
                PrimitiveTypeCode.UInt32 => 0x09,
                PrimitiveTypeCode.Int64 => 0x0a,
                PrimitiveTypeCode.UInt64 => 0x0b,
                PrimitiveTypeCode.Single => 0x0c,
                PrimitiveTypeCode.Double => 0x0d,
                PrimitiveTypeCode.String => 0x0e,
                PrimitiveTypeCode.IntPtr => 0x18,
                PrimitiveTypeCode.UIntPtr => 0x19,
                PrimitiveTypeCode.Object => 0x1c,
                _ => 0x12,
            };
        }
        if (t.Kind == TypeKind.Class && t.Class is not null)
        {
            if (IsClosedGenericClass(t.Class)) return 0x15;  // IL2CPP_TYPE_GENERICINST
            return (t.Class.IsValueType || t.Class.IsEnum) ? 0x11 : 0x12;
        }
        return 0x12;
    }

    private static string TypeInfoExprForTypeDesc(CppEmitter emitter, TypeDesc t)
    {
        if (t.Kind == TypeKind.ByRef && t.Element is not null)
            return TypeInfoExprForTypeDesc(emitter, t.Element);
        if (t.Kind == TypeKind.Primitive)
        {
            return t.Primitive switch
            {
                PrimitiveTypeCode.Void => "&dn2cpp_void_type",
                PrimitiveTypeCode.Boolean => "&dn2cpp_bool_type",
                PrimitiveTypeCode.Char => "&dn2cpp_char_type",
                PrimitiveTypeCode.SByte => "&dn2cpp_sbyte_type",
                PrimitiveTypeCode.Byte => "&dn2cpp_byte_type",
                PrimitiveTypeCode.Int16 => "&dn2cpp_int16_type",
                PrimitiveTypeCode.UInt16 => "&dn2cpp_uint16_type",
                PrimitiveTypeCode.Int32 => "&dn2cpp_int32_type",
                PrimitiveTypeCode.UInt32 => "&dn2cpp_uint32_type",
                PrimitiveTypeCode.Int64 => "&dn2cpp_int64_type",
                PrimitiveTypeCode.UInt64 => "&dn2cpp_uint64_type",
                PrimitiveTypeCode.Single => "&dn2cpp_single_type",
                PrimitiveTypeCode.Double => "&dn2cpp_double_type",
                PrimitiveTypeCode.String => "&dn2cpp_string_type",
                PrimitiveTypeCode.IntPtr => "&dn2cpp_intptr_type",
                PrimitiveTypeCode.UIntPtr => "&dn2cpp_uintptr_type",
                PrimitiveTypeCode.Object => "&dn2cpp_object_type",
                _ => "nullptr",
            };
        }
        if (t.Kind == TypeKind.Class && t.Class is { } tc && !IsOpenGenericClass(tc))
        {
            if (tc.FullName == "System.DateTime") return "&dn2cpp_datetime_type";
            if (tc.FullName == "System.TimeSpan") return "&dn2cpp_timespan_type";
            if (tc.FullName == "System.Decimal") return "&dn2cpp_decimal_type";
            try { return emitter.TypeInfoRef(tc, "radical metadata"); }
            catch { return "nullptr"; }
        }
        return "nullptr";
    }

    /// <summary>The IL2CPP name managed::class_full_name builds by walking declaring types: Ns.Outer/Inner.
    /// dn2cpp keeps a nested type's FullName bare (simple name, no namespace), so the enclosing chain comes
    /// from the TypeDef rows. Icall names and every class/type-desc name use this spelling.</summary>
    internal static string Il2CppNameOf(ClassInfo cls)
    {
        string name = cls.FullName.Replace('+', '/');
        // A closed generic's FullName already folds its enclosing chain and type arguments in
        // (Outer_Inner_Int32): prefixing the declaring type would double it.
        if (cls.Handle.IsNil || IsClosedGenericClass(cls)) return name;
        var reader = cls.Module.Reader;
        var decl = reader.GetTypeDefinition(cls.Handle).GetDeclaringType();
        if (decl.IsNil) return name;
        return ClrDefNameOf(reader, decl).Replace('+', '/') + "/" + name;
    }

    private static string ClrDefNameOf(MetadataReader reader, TypeDefinitionHandle handle)
    {
        var td = reader.GetTypeDefinition(handle);
        string name = reader.GetString(td.Name);
        var decl = td.GetDeclaringType();
        if (!decl.IsNil)
            return ClrDefNameOf(reader, decl) + "+" + name;
        string ns = reader.GetString(td.Namespace);
        return string.IsNullOrEmpty(ns) ? name : (ns + "." + name);
    }

    private static string ClrAssemblyNameForNrbf(string? asmName)
    {
        if (string.IsNullOrEmpty(asmName)
            || asmName.Equals("System.Private.CoreLib", StringComparison.OrdinalIgnoreCase)
            || asmName.Equals("mscorlib", StringComparison.OrdinalIgnoreCase)
            || asmName.Equals("netstandard", StringComparison.OrdinalIgnoreCase))
        {
            return "mscorlib, Version=4.0.0.0, Culture=neutral, PublicKeyToken=b77a5c561934e089";
        }
        return $"{asmName}, Version=0.0.0.0, Culture=neutral, PublicKeyToken=null";
    }

    private static string ClrAssemblyOfTypeDesc(TypeDesc t)
    {
        if (t.Kind == TypeKind.ByRef || t.Kind == TypeKind.Pointer
            || t.Kind == TypeKind.SZArray || t.Kind == TypeKind.MDArray)
        {
            return t.Element is not null ? ClrAssemblyOfTypeDesc(t.Element) : ClrAssemblyNameForNrbf(null);
        }
        if (t.Kind == TypeKind.Class && t.Class is not null)
            return ClrAssemblyNameForNrbf(t.Class.Module.AssemblyName);
        return ClrAssemblyNameForNrbf(null);
    }

    private static string ClrFullNameOf(TypeDesc t)
    {
        if (t.Kind == TypeKind.ByRef && t.Element is not null) return ClrFullNameOf(t.Element) + "&";
        if (t.Kind == TypeKind.Pointer && t.Element is not null) return ClrFullNameOf(t.Element) + "*";
        if (t.Kind == TypeKind.SZArray && t.Element is not null) return ClrFullNameOf(t.Element) + "[]";
        if (t.Kind == TypeKind.MDArray && t.Element is not null) return ClrFullNameOf(t.Element) + "[" + new string(',', Math.Max(0, t.Rank - 1)) + "]";
        if (t.Kind == TypeKind.Class && t.Class is not null) return ClrFullNameOf(t.Class);
        return FullNameOf(t);
    }

    private static string ClrAssemblyQualifiedNameOf(TypeDesc t)
        => $"{ClrFullNameOf(t)}, {ClrAssemblyOfTypeDesc(t)}";

    private static string ClrFullNameOf(ClassInfo cls)
    {
        string baseName = !cls.Handle.IsNil ? ClrDefNameOf(cls.Module.Reader, cls.Handle) : cls.FullName;
        if (cls.Context.TypeArgs.Length == 0)
            return baseName;
        var sb = new StringBuilder();
        sb.Append(baseName).Append('[');
        for (int i = 0; i < cls.Context.TypeArgs.Length; i++)
        {
            if (i > 0) sb.Append(',');
            sb.Append('[').Append(ClrAssemblyQualifiedNameOf(cls.Context.TypeArgs[i])).Append(']');
        }
        sb.Append(']');
        return sb.ToString();
    }

    internal static string FullNameOf(TypeDesc t)
    {
        if (t.Kind == TypeKind.ByRef && t.Element is not null) return FullNameOf(t.Element) + "&";
        if (t.Kind == TypeKind.Pointer && t.Element is not null) return FullNameOf(t.Element) + "*";
        if (t.Kind == TypeKind.SZArray && t.Element is not null) return FullNameOf(t.Element) + "[]";
        if (t.Kind == TypeKind.MDArray && t.Element is not null) return FullNameOf(t.Element) + "[" + new string(',', Math.Max(0, t.Rank - 1)) + "]";
        if (t.Kind == TypeKind.Class && t.Class is not null) return Il2CppNameOf(t.Class);
        if (t.Kind == TypeKind.External && t.ExternalName is not null) return t.ExternalName.Replace('+', '/');
        if (t.Kind == TypeKind.Primitive)
        {
            return t.Primitive switch
            {
                PrimitiveTypeCode.Void => "System.Void",
                PrimitiveTypeCode.Boolean => "System.Boolean",
                PrimitiveTypeCode.Char => "System.Char",
                PrimitiveTypeCode.SByte => "System.SByte",
                PrimitiveTypeCode.Byte => "System.Byte",
                PrimitiveTypeCode.Int16 => "System.Int16",
                PrimitiveTypeCode.UInt16 => "System.UInt16",
                PrimitiveTypeCode.Int32 => "System.Int32",
                PrimitiveTypeCode.UInt32 => "System.UInt32",
                PrimitiveTypeCode.Int64 => "System.Int64",
                PrimitiveTypeCode.UInt64 => "System.UInt64",
                PrimitiveTypeCode.Single => "System.Single",
                PrimitiveTypeCode.Double => "System.Double",
                PrimitiveTypeCode.String => "System.String",
                PrimitiveTypeCode.IntPtr => "System.IntPtr",
                PrimitiveTypeCode.UIntPtr => "System.UIntPtr",
                PrimitiveTypeCode.Object => "System.Object",
                _ => "System.Object",
            };
        }
        return "System.Object";
    }

    // Non-CoreLib classes reachable from serialized instance fields of the game's (non-engine-module)
    // classes, transitively and with their base classes. The runtime reads serialized data through
    // these: a field whose class is missing from the table has an unknown size.
    private HashSet<ClassInfo> SerializedFieldClosure(IReadOnlyList<ClassInfo> classes)
    {
        var result = new HashSet<ClassInfo>();
        var scanned = new HashSet<ClassInfo>();
        var queue = new Queue<ClassInfo>();
        void Reference(TypeDesc td)
        {
            var u = UnwrapArrays(td);
            if (u.Kind != TypeKind.Class || u.Class is not { } uc || IsOpenGenericClass(uc) || IsStrippedUiToolkitClass(uc))
                return;
            foreach (var arg in uc.Context.TypeArgs)
                Reference(arg);
            for (ClassInfo? walk = uc; walk is not null; walk = walk.BaseClass)
            {
                if (IsOpenGenericClass(walk) || IsStrippedUiToolkitClass(walk) || RadicalCallIntrinsics.IsCoreLibOrBcl(walk.Module.AssemblyName ?? ""))
                    break;
                if (!result.Add(walk))
                    break;
                queue.Enqueue(walk);
            }
        }
        void ScanFields(ClassInfo cls)
        {
            if (!scanned.Add(cls) || cls.IsInterface || IsStrippedUiToolkitClass(cls))
                return;
            foreach (var f in cls.Fields)
            {
                if (f.IsStatic || f.IsLiteral || ((int)f.Attributes & 0x80 /* NotSerialized */) != 0)
                    continue;
                Reference(f.Type);
            }
        }
        foreach (var cls in classes)
        {
            if (IsOpenGenericClass(cls) || IsStrippedUiToolkitClass(cls)) continue;
            string asmName = cls.Module.AssemblyName ?? "";
            if (RadicalCallIntrinsics.IsCoreLibOrBcl(asmName) || IsCoreUnityEngineModule(asmName)) continue;
            for (ClassInfo? walk = cls; walk is not null; walk = walk.BaseClass)
            {
                if (IsOpenGenericClass(walk) || RadicalCallIntrinsics.IsCoreLibOrBcl(walk.Module.AssemblyName ?? ""))
                    break;
                ScanFields(walk);
            }
        }
        while (queue.Count > 0)
            ScanFields(queue.Dequeue());
        return result;
    }

    /// <summary>Whether Unity's serializer writes the field: an instance field that is public or carries
    /// [SerializeField] / [SerializeReference], and is neither [NonSerialized] nor readonly.</summary>
    internal static bool IsUnitySerializedField(FieldInfo f)
    {
        var attrs = f.Attributes;
        if (f.IsStatic || f.IsLiteral || (attrs & FieldAttributes.NotSerialized) != 0 || (attrs & FieldAttributes.InitOnly) != 0)
            return false;
        if ((attrs & FieldAttributes.FieldAccessMask) == FieldAttributes.Public)
            return true;
        if (f.Handle.IsNil)
            return false;
        var reader = f.DeclaringClass.Module.Reader;
        foreach (var cah in reader.GetFieldDefinition(f.Handle).GetCustomAttributes())
        {
            string? name = ResolveCustomAttrTypeName(reader, reader.GetCustomAttribute(cah));
            if (name is "UnityEngine.SerializeField" or "UnityEngine.SerializeReference")
                return true;
        }
        return false;
    }

    /// <summary>Whether the method row of <paramref name="m"/> gets an invoker: its own body, or (a closed
    /// generic over reference types) its shared owner's.</summary>
    private static bool HasInvokableBody(CppEmitter emitter, ClassInfo cls, MethodInfo m) =>
        CanEmitTypedInvoker(emitter, m)
        || (SharedOwnerMethod(cls, m) is { } owned && CanEmitTypedInvoker(emitter, owned));

    /// <summary>The method of <paramref name="cls"/>'s shared owner that stands for <paramref name="m"/>: the
    /// same template member, at the same position in the owner's method list.</summary>
    private static MethodInfo? SharedOwnerMethod(ClassInfo cls, MethodInfo m)
    {
        if (cls.SharedOwner is not { } owner || m.IsStatic) return null;
        var mine = cls.Methods;
        var theirs = owner.Methods;
        int i = mine.IndexOf(m);
        if (i < 0 || i >= theirs.Count) return null;
        var o = theirs[i];
        if (o.Name != m.Name || o.Signature.ParameterTypes.Length != m.Signature.ParameterTypes.Length) return null;
        return o;
    }

    private static bool IsDirectBoolReturn(TypeDesc t)
        => t.Kind == TypeKind.Primitive && t.Primitive == PrimitiveTypeCode.Boolean;

    private static bool IsDirectObjReturn(TypeDesc t)
    {
        if (t.Kind == TypeKind.Pointer || t.Kind == TypeKind.ByRef) return false;
        if (t.Kind == TypeKind.Class && t.Class is { IsValueType: true }) return false;
        string cpp = CppTypes.Of(t);
        return cpp.EndsWith("*", StringComparison.Ordinal) && !cpp.StartsWith("const ", StringComparison.Ordinal);
    }

    private static bool CanEmitTypedInvoker(CppEmitter emitter, MethodInfo m)
    {
        if (m.Rva == 0 || IsOpenGenericMethod(m) || m.Emittable.RgctxParam) return false;
        if (IsOpenGenericClass(m.DeclaringClass) || m.DeclaringClass.IsInterface) return false;
        if (m.DeclaringClass.IsValueType && CoreIntrinsics.SpecialTypeCppName(m.DeclaringClass.FullName) is not null) return false;
        if (RadicalCallIntrinsics.IsRadicalInternalCall(m.DeclaringClass, m)) return false;
        try
        {
            _ = emitter.RequireDefinedBodySymbol(m, "radical invoker probe");
            // A `const T*` mapping (CultureInfo, NumberFormatInfo) is a headerless
            // intrinsic payload, not a Dn2CppObject: it can neither be boxed into
            // nor read back from the invoker's object slots.
            if (CppTypes.Of(m.Signature.ReturnType).StartsWith("const ", StringComparison.Ordinal)) return false;
            // A ref return would come back as the raw address where IL2CPP boxes the value it refers to; nothing the
            // engine calls by reflection returns by reference, so those get no invoker.
            if (m.Signature.ReturnType.Kind == TypeKind.ByRef) return false;
            foreach (var p in m.Signature.ParameterTypes)
            {
                // A by-ref parameter is fine: its args slot is the caller's pointer to the storage (IL2CPP's
                // runtime_invoke convention), passed through unboxed and handed on as the T* the body takes.
                // A pointer parameter isn't (IL2CPP passes the pointer's value there, boxed).
                if (p.Kind == TypeKind.Pointer) return false;
                if (p.Kind == TypeKind.ByRef && p.Element is { Kind: TypeKind.Pointer }) return false;
                if (CppTypes.Of(p).StartsWith("const ", StringComparison.Ordinal)) return false;
            }
            return true;
        }
        catch
        {
            return false;
        }
    }

    public void EmitEpilogue(CppEmitter emitter, StringBuilder sb, IReadOnlyList<MethodInfo> cctors)
    {
        sb.AppendLine();
        sb.AppendLine("// ==== Radical il2cpp_api.h Metadata & Bootstrap Epilogue ====");

        // Emit runtime bootstrap callback invoked by il2cpp_init().
        sb.AppendLine("static void dn2cpp_radical_init_runtime()");
        sb.AppendLine("{");
        emitter.EmitInitCalls(sb, Array.Empty<MethodInfo>());
        emitter.EmitModuleInitializerCalls(sb, cctors, propagateFailure: false);
        sb.AppendLine("}");
        sb.AppendLine();

        // Collect all non-CoreLib concrete classes plus System.Object / System.String / primitives.
        // Static or uninstantiated UnityEngine.* classes (e.g. QualitySettings, Time, SerializeField)
        // have no dn2cpp TypeInfo emitted; synthesize a lightweight stub Dn2CppTypeInfo so Radical
        // can still discover their classes, attributes, and InternalCall declarations.
        var byAssembly = new Dictionary<string, List<ClassInfo>>(StringComparer.Ordinal);
        var tiByClass = new Dictionary<ClassInfo, string>();
        var tiByFullName = new Dictionary<string, string>(StringComparer.Ordinal);
        // A nested type's FullName is bare (empty namespace, simple name), so its declaring type comes from the
        // metadata row: (module reader, TypeDef) -> the declaring class's TypeInfo, for non-generic and open definitions.
        var tiByDef = new Dictionary<(MetadataReader, TypeDefinitionHandle), string>();
        bool split = _invokerUnitDir is not null;
        // Symbols other units refer to: external linkage when the tables are split, internal otherwise.
        string shared = split ? "extern const" : "static const";
        var stubDefs = new Dictionary<ClassInfo, string>();
        var usedIds = new Dictionary<string, string>(StringComparer.Ordinal);
        // A name from a key: its stable id, made unique (in emission order) if two keys ever share one.
        string NameFor(string prefix, string key)
        {
            string id = StableId(key);
            string name = prefix + id;
            for (int n = 1; usedIds.TryGetValue(name, out string? other) && other != key; n++)
                name = $"{prefix}{id}_{n}";
            usedIds[name] = key;
            return name;
        }
        var coreIncludeMethods = new HashSet<ClassInfo>();
        var namedCoreOnly = new HashSet<ClassInfo>();
        var allClasses = emitter.Classes.ToList();
        var fieldReferenced = SerializedFieldClosure(allClasses);
        foreach (var cls in allClasses)
        {
            if (IsOpenGenericClass(cls) || IsStrippedUiToolkitClass(cls)) continue;
            string asmName = cls.Module.AssemblyName ?? "unknown";
            bool isCore = RadicalCallIntrinsics.IsCoreLibOrBcl(asmName);
            // ExecutionEngineException: what il2cpp_runtime_invoke raises for a method without an invoker, findable by
            // name like the exceptions above.
            bool isStandardCore = cls.FullName == "System.Object" || cls.FullName == "System.String"
                || cls.FullName == "System.Exception" || cls.FullName == "System.ValueType"
                || cls.FullName == "System.ExecutionEngineException"
                || IsClosedGenericList(cls);
            bool isExtraSerCore = isCore && !isStandardCore
                && IsExtraSerializableCoreType(cls)
                && (cls.IsEnum || emitter.HasEmittedLayout(cls));
            // A BCL class something calls by name (a preserve rule, the engine list): listed with those methods only.
            bool isNamedCore = isCore && !isStandardCore && cls.Methods.Any(m => !IsOpenGenericMethod(m) && IsNamedByRule(cls, m));
            if (isCore && !isStandardCore && !isExtraSerCore && !isNamedCore)
                continue;
            if (!isCore || isStandardCore)
                coreIncludeMethods.Add(cls);
            if (isNamedCore)
            {
                coreIncludeMethods.Add(cls);
                namedCoreOnly.Add(cls);
            }

            string tiExpr = "nullptr";
            try { tiExpr = emitter.TypeInfoRef(cls, "radical class table"); }
            catch { tiExpr = "nullptr"; }
            if (tiExpr == "nullptr")
            {
                bool keep = s_unityEngineCoreClasses.Contains(cls.FullName)
                    || s_engineLookupClasses.Contains(cls.FullName)
                    || _dataEngineClasses.Contains(cls.FullName)
                    || fieldReferenced.Contains(cls)
                    || cls.Methods.Any(HasRuntimeInitializeOnLoadMethod);
                if (_trimEngineMetadata && IsCoreUnityEngineModule(asmName))
                {
                    // Only the engine classes something can reach: emitted icalls, engine init,
                    // runtime lookups, PlayerLoop marker structs, and serialized field types (above).
                    keep = keep
                        || cls.FullName == "UnityEngine.ClassLibraryInitializer"
                        || cls.FullName == "UnityEngine.UnitySynchronizationContext"
                        || IsInOutermostNamespace(cls, "UnityEngine.PlayerLoop")
                        || cls.Methods.Any(m => RadicalCallIntrinsics.IsRadicalInternalCall(cls, m)
                            && _callIntrinsics.EmittedIcalls.ContainsKey(RadicalCallIntrinsics.IcallFullName(m)));
                }
                else
                {
                    keep = keep
                        || asmName.StartsWith("UnityEngine", StringComparison.OrdinalIgnoreCase)
                        || emitter.IsAppModuleClass(cls)
                        || _rootAssemblies.Contains(asmName)
                        || IsClassPreserved(cls)
                        || cls.Methods.Any(m => RadicalCallIntrinsics.IsRadicalInternalCall(cls, m));
                }
                if (!keep) continue;
                string stubName = NameFor("_rad_sti_", "stub|" + asmName + "|" + Il2CppNameOf(cls));
                stubDefs.Add(cls, stubName);
                tiExpr = "&" + stubName;
            }

            AddClass(cls, asmName, tiExpr);
        }

        // The runtime names a nested class by walking declaring_ti (Ns.Outer/Inner): icall names, the
        // full_name lookups and RuntimeInitializeOnLoads.json's Outer/Inner all depend on it. So every
        // enclosing type of a kept nested class stays in the table, as a stub (no methods) when the
        // filter above dropped it. A generic enclosing type has no single row and ends the walk.
        foreach (var cls in tiByClass.Keys.ToList())
        {
            if (cls.Handle.IsNil) continue;
            var reader = cls.Module.Reader;
            for (var decl = reader.GetTypeDefinition(cls.Handle).GetDeclaringType(); !decl.IsNil;
                 decl = reader.GetTypeDefinition(decl).GetDeclaringType())
            {
                if (tiByDef.ContainsKey((reader, decl))) continue;
                if (!cls.Module.ClassMap.TryGetValue(decl, out var outer) || IsOpenGenericClass(outer)) break;
                string tiExpr = "nullptr";
                try { tiExpr = emitter.TypeInfoRef(outer, "radical class table"); }
                catch { tiExpr = "nullptr"; }
                if (tiExpr == "nullptr")
                {
                    string stubName = NameFor("_rad_sti_", "stub|" + (outer.Module.AssemblyName ?? "unknown") + "|" + Il2CppNameOf(outer));
                    stubDefs.Add(outer, stubName);
                    tiExpr = "&" + stubName;
                }
                AddClass(outer, outer.Module.AssemblyName ?? "unknown", tiExpr);
            }
        }

        void AddClass(ClassInfo cls, string asmName, string tiExpr)
        {
            tiByClass[cls] = tiExpr;
            tiByFullName.TryAdd(cls.FullName, tiExpr);
            if (!cls.Handle.IsNil && !IsClosedGenericClass(cls)) tiByDef.TryAdd((cls.Module.Reader, cls.Handle), tiExpr);
            if (!byAssembly.TryGetValue(asmName, out var list))
            {
                list = new List<ClassInfo>();
                byAssembly[asmName] = list;
            }
            list.Add(cls);
        }

        // The metadata units, and what goes where (all of it in generated.cpp without units).
        int classTotal = byAssembly.Values.Sum(l => l.Count);
        int metaCount = split ? UnitCount(classTotal, ClassesPerMetadataUnit) : 1;
        var metaUnits = new List<StringBuilder>();
        for (int u = 0; u < metaCount; u++) metaUnits.Add(split ? new StringBuilder() : sb);
        (string Expr, ClassInfo? StubAncestor) ParentTi(ClassInfo cls)
        {
            var seen = new HashSet<ClassInfo> { cls };
            for (var b = cls.BaseClass; b is not null && seen.Add(b); b = b.BaseClass)
            {
                if (IsOpenGenericClass(b)) continue;
                if (tiByClass.TryGetValue(b, out string? pti))
                    return (pti, stubDefs.ContainsKey(b) ? b : null);
                // Reflection trimming can remove an intermediate base.
                try
                {
                    string expr = emitter.TypeInfoRef(b, "radical parent ti");
                    if (expr != "nullptr") return (expr, null);
                }
                catch (InvalidOperationException) { continue; }
            }
            return (!cls.IsInterface && cls.FullName != "System.Object" ? "&dn2cpp_object_type" : "nullptr", null);
        }

        // Emit parents first for single-unit builds. Split units already generate
        // extern declarations for _rad_sti_ references across buckets.
        var emittedStubs = new HashSet<ClassInfo>();
        var activeStubs = new HashSet<ClassInfo>();
        void EmitStub(ClassInfo cls)
        {
            if (emittedStubs.Contains(cls)) return;
            activeStubs.Add(cls);
            var (parent, b) = ParentTi(cls);
            if (b is not null)
            {
                if (activeStubs.Contains(b)) parent = "nullptr";
                else EmitStub(b);
            }
            string name = stubDefs[cls];
            string label = RadicalCallIntrinsics.EscapeCppString(Il2CppNameOf(cls));
            metaUnits[Bucket(name, metaCount)].AppendLine($"{shared} Dn2CppTypeInfo {name} = {{ {label}, {parent} }};");
            activeStubs.Remove(cls);
            emittedStubs.Add(cls);
        }
        foreach (var cls in stubDefs.Keys) EmitStub(cls);

        // Emit one shared global BSS slot per distinct Unity/Radical InternalCall name, in
        // deterministic sorted order and stably bucketed across metadata units.
        var icallSlotOwners = new Dictionary<string, string>(StringComparer.Ordinal);
        foreach (string icallName in _callIntrinsics.EmittedIcalls.Keys.OrderBy(k => k, StringComparer.Ordinal))
        {
            string slotName = RadicalCallIntrinsics.IcallSlotName(icallName);
            if (icallSlotOwners.TryGetValue(slotName, out string? prev))
                throw new InvalidOperationException(
                    $"Radical icall slot hash collision between '{prev}' and '{icallName}' ({slotName}).");
            icallSlotOwners[slotName] = icallName;
            metaUnits[Bucket(icallName, metaCount)].AppendLine(
                $"RADICAL_DN2CPP_ICALL_SLOT_VIS std::atomic<void*> {slotName}{{nullptr}};");
        }

        var typeDescCache = new Dictionary<string, string>(StringComparer.Ordinal);
        var attrListCache = new Dictionary<string, string>(StringComparer.Ordinal);
        var paramListCache = new Dictionary<string, string>(StringComparer.Ordinal);
        static byte CheckedU8(long value, string context)
        {
            if (value < 0 || value > byte.MaxValue)
                throw new InvalidOperationException($"Radical metadata value {value} for {context} exceeds uint8_t range.");
            return (byte)value;
        }
        static ushort CheckedU16(long value, string context)
        {
            if (value < 0 || value > ushort.MaxValue)
                throw new InvalidOperationException($"Radical metadata value {value} for {context} exceeds uint16_t range.");
            return (ushort)value;
        }

        string EmitTypeDescRaw(string tiExpr, int te, bool byref, string fn, string elemExpr, int arrRank)
        {
            byte te8 = CheckedU8(te, $"RadicalTypeDesc.type_enum ({fn})");
            byte rank8 = CheckedU8(arrRank, $"RadicalTypeDesc.array_rank ({fn})");
            string key = $"{tiExpr}|{te8}|{(byref ? 1 : 0)}|{fn}|{elemExpr}|{rank8}";
            if (typeDescCache.TryGetValue(key, out string? existing)) return existing;
            string varName = NameFor("_rad_td_", key);
            metaUnits[Bucket(key, metaCount)].AppendLine($"{shared} RadicalTypeDesc {varName} = {{ {tiExpr}, {RadicalCallIntrinsics.EscapeCppString(fn)}, {elemExpr}, {te8}u, {rank8}u, {(byref ? "true" : "false")} }};");
            typeDescCache[key] = varName;
            return varName;
        }
        string EmitTypeDesc(TypeDesc td)
        {
            string tiExpr = TypeInfoExprForTypeDesc(emitter, td);
            int te = Il2CppTypeEnumOf(td);
            bool byref = td.Kind == TypeKind.ByRef;
            string fn = FullNameOf(td);
            string elemExpr = "nullptr";
            int arrRank = 0;
            if ((td.Kind == TypeKind.SZArray || td.Kind == TypeKind.MDArray || td.Kind == TypeKind.Pointer) && td.Element is not null)
            {
                elemExpr = "&" + EmitTypeDesc(td.Element);
                arrRank = td.Kind == TypeKind.SZArray ? 1 : (td.Kind == TypeKind.MDArray ? Math.Max(1, td.Rank) : 0);
            }
            return EmitTypeDescRaw(tiExpr, te, byref, fn, elemExpr, arrRank);
        }

        // One typed invoker per method body, named after the body's symbol; with units they are written after
        // the tables, each to the invoker unit its symbol hashes to.
        var invokerOf = new Dictionary<string, string>(StringComparer.Ordinal);
        var invokers = new List<(string Name, string Sym, MethodInfo Body)>();
        var classKeys = new HashSet<string>(StringComparer.Ordinal);
        var asmVars = new List<string>();
        int asmIdx = 0;

        foreach (var kv in byAssembly)
        {
            string asmName = kv.Key;
            string imgName = asmName.EndsWith(".dll", StringComparison.OrdinalIgnoreCase) ? asmName : (asmName + ".dll");
            var classVars = new List<string>();

            foreach (var cls in kv.Value)
            {
                // The class's stable name and its unit: its assembly and names, unique in emission order.
                string classKey = asmName + "|" + ClrFullNameOf(cls) + "|" + Il2CppNameOf(cls);
                for (int n = 1; !classKeys.Add(classKey); n++) classKey = $"{asmName}|{ClrFullNameOf(cls)}|{Il2CppNameOf(cls)}#{n}";
                string cid = NameFor("_rad_cls_", classKey)["_rad_cls_".Length..];
                var cu = metaUnits[Bucket(classKey, metaCount)];
                string tiExpr = tiByClass[cls];
                string il2cppName = Il2CppNameOf(cls);
                int clsEnum = cls.FullName == "System.String" ? 0x0e
                    : cls.FullName == "System.Object" ? 0x1c
                    : IsClosedGenericClass(cls) ? 0x15
                    : (cls.IsValueType || cls.IsEnum) ? 0x11 : 0x12;
                string byvalVar = EmitTypeDescRaw(tiExpr, clsEnum, false, il2cppName, "nullptr", 0);

                // Emit fields table (instance + static).
                var fieldRows = new List<string>();
                foreach (var f in cls.Fields)
                {
                    if ((f.Attributes & FieldAttributes.Literal) != 0) continue;
                    string ftd = EmitTypeDesc(f.Type);

                    // Collect custom attributes on this field (e.g. UnityEngine.SerializeField).
                    string attrPtr = "nullptr";
                    int attrCount = 0;
                    if (!f.Handle.IsNil)
                    {
                        var attrTis = new List<string>();
                        var reader = cls.Module.Reader;
                        var fdef = reader.GetFieldDefinition(f.Handle);
                        foreach (var cah in fdef.GetCustomAttributes())
                        {
                            var ca = reader.GetCustomAttribute(cah);
                            string? attrName = ResolveCustomAttrTypeName(reader, ca);
                            if (attrName is null) continue;
                            if (tiByFullName.TryGetValue(attrName, out string? attrTi))
                            {
                                attrTis.Add(attrTi);
                            }
                            else
                            {
                                var attrCls = emitter.Classes.FirstOrDefault(x => !IsOpenGenericClass(x) && x.FullName == attrName);
                                if (attrCls is not null)
                                {
                                    try { attrTis.Add(emitter.TypeInfoRef(attrCls, "field custom attr")); }
                                    catch { }
                                }
                            }
                        }
                        if (attrTis.Count > 0)
                        {
                            string attrKey = string.Join(", ", attrTis);
                            if (!attrListCache.TryGetValue(attrKey, out string? av))
                            {
                                av = NameFor("_rad_fattrs_", attrKey);
                                metaUnits[Bucket(attrKey, metaCount)].AppendLine($"{shared} Dn2CppTypeInfo* const {av}[] = {{ {attrKey} }};");
                                attrListCache[attrKey] = av;
                            }
                            attrPtr = av;
                            attrCount = attrTis.Count;
                        }
                    }

                    string offsetExpr = "kRadicalInvalidFieldOffset";
                    string staticAddrExpr = "nullptr";
                    if (!f.IsStatic)
                    {
                        if (emitter.HasEmittedLayout(cls))
                        {
                            string baseOff = cls.IsValueType ? "sizeof(Dn2CppObject) + " : "";
                            offsetExpr = $"({baseOff}__builtin_offsetof({cls.CppStructName}, {f.CppName}))";
                        }
                        else if (cls.FullName == "System.Exception")
                        {
                            offsetExpr = f.Name switch
                            {
                                "_message" => "__builtin_offsetof(Dn2CppExceptionObject, message)",
                                "_innerException" => "__builtin_offsetof(Dn2CppExceptionObject, inner)",
                                "_HResult" => "__builtin_offsetof(Dn2CppExceptionObject, hresult)",
                                _ => "kRadicalInvalidFieldOffset",
                            };
                        }
                        else if (cls.FullName == "System.AggregateException")
                        {
                            offsetExpr = f.Name switch
                            {
                                "m_innerExceptions" => "__builtin_offsetof(Dn2CppAggregateExceptionObject, innerExceptions)",
                                _ => "kRadicalInvalidFieldOffset",
                            };
                        }
                    }
                    else if (!f.IsLiteral && emitter.HasEmittedStaticField(f))
                    {
                        staticAddrExpr = $"+[]() -> void* {{ return reinterpret_cast<void*>(&({f.CppStaticAccess})); }}";
                    }

                    ushort fFlags = CheckedU16((int)f.Attributes, $"RadicalFieldDesc.flags ({il2cppName}.{f.Name})");
                    ushort fAttrCount = CheckedU16(attrCount, $"RadicalFieldDesc.custom_attr_count ({il2cppName}.{f.Name})");
                    fieldRows.Add(
                        $"    {{ {RadicalCallIntrinsics.EscapeCppString(f.Name)}, &{ftd}, {staticAddrExpr}, {attrPtr}, " +
                        $"static_cast<uint32_t>({offsetExpr}), {fFlags}u, {fAttrCount}u }}");
                }

                string fieldsVar = "nullptr";
                if (fieldRows.Count > 0)
                {
                    fieldsVar = $"_rad_fields_{cid}";
                    cu.AppendLine($"static const RadicalFieldDesc {fieldsVar}[] = {{");
                    foreach (var row in fieldRows) cu.AppendLine(row + ",");
                    cu.AppendLine("};");
                }

                // Emit methods table + typed invoker thunks.
                var methodRows = new List<string>();
                int mLocalIdx = 0;
                // --trim-reflection also trims method tables to what the runtime calls by name.
                // Without it every method stays listed: --probe, RADICAL_RENDER_PROBE and
                // RADICAL_ICALL_TRACE look engine wrappers up by name.
                bool trimMethods = _trimEngineMetadata;
                bool clsIsCoreLib = trimMethods && RadicalCallIntrinsics.IsCoreLibOrBcl(asmName);
                bool clsIsClosedList = clsIsCoreLib && IsClosedGenericList(cls);
                bool clsIsCoreUnity = trimMethods && IsCoreUnityEngineModule(asmName);
                bool clsIsTrimmedNonObject = trimMethods && !clsIsCoreLib && !clsIsCoreUnity
                    && (cls.IsValueType || IsCompilerGeneratedOrStateMachine(cls));
                bool clsIsEnumerator = clsIsTrimmedNonObject && ImplementsInterface(cls, "System.Collections.IEnumerator");
                if (coreIncludeMethods.Contains(cls))
                foreach (var m in cls.Methods)
                {
                    if (IsOpenGenericMethod(m)) continue;
                    bool isIcall = RadicalCallIntrinsics.IsRadicalInternalCall(cls, m);
                    // Called by name from outside IL (KeptByName): listed whatever the trim, so a lookup finds it. A
                    // BCL class listed only for such methods lists nothing else.
                    bool namedOnly = namedCoreOnly.Contains(cls);
                    bool keptByName = (trimMethods || namedOnly) && KeptByName(cls, m);
                    if (namedOnly && !keptByName) continue;
                    if (keptByName)
                    {
                        // listed as it is, body or not
                    }
                    else if (clsIsClosedList)
                    {
                        if (!(m.Name == ".ctor" && !m.IsStatic && m.Signature.ParameterTypes.Length == 0))
                            continue;
                    }
                    else if (clsIsCoreLib)
                    {
                        bool keepCore = (cls.FullName == "System.Exception" && m.Name == "get_StackTrace" && m.Signature.ParameterTypes.Length == 0)
                            || (m.Name == ".ctor" && !m.IsStatic && m.Signature.ParameterTypes.Length == 0);
                        if (!keepCore) continue;
                    }
                    else if (clsIsCoreUnity)
                    {
                        bool keepUnity = (isIcall && _callIntrinsics.EmittedIcalls.ContainsKey(RadicalCallIntrinsics.IcallFullName(m)))
                            || (m.Name == ".ctor" && !m.IsStatic && m.Signature.ParameterTypes.Length == 0 && emitter.HasEmittedStruct(cls))
                            || HasRuntimeInitializeOnLoadMethod(m)
                            || (cls.FullName == "UnityEngine.ClassLibraryInitializer" && m.Name == "Init")
                            || (cls.FullName == "UnityEngine.UnitySynchronizationContext"
                                && (m.Name == "InitializeSynchronizationContext" || m.Name == "ExecuteTasks"));
                        if (!keepUnity) continue;
                    }
                    else if (clsIsTrimmedNonObject)
                    {
                        bool keepSpecial = isIcall
                            || (m.Name == ".ctor" && !m.IsStatic && m.Signature.ParameterTypes.Length == 0)
                            || HasRuntimeInitializeOnLoadMethod(m)
                            || m.Name == "OnBeforeSerialize" || m.Name == "OnAfterDeserialize"
                            || m.Name.EndsWith(".OnBeforeSerialize", StringComparison.Ordinal)
                            || m.Name.EndsWith(".OnAfterDeserialize", StringComparison.Ordinal)
                            || (clsIsEnumerator && (m.Name == "MoveNext" || m.Name == "get_Current"
                                || m.Name.EndsWith(".MoveNext", StringComparison.Ordinal)
                                || m.Name.EndsWith(".get_Current", StringComparison.Ordinal)));
                        if (!keepSpecial || (!isIcall && !HasInvokableBody(emitter, cls, m)))
                            continue;
                    }
                    else if (trimMethods && !isIcall && !HasInvokableBody(emitter, cls, m))
                    {
                        // Skip non-icall methods with no emitted invokable body (never reachable via il2cpp_runtime_invoke).
                        // A closed generic's constructor running its shared owner's body stays: the deserializer
                        // calls it by name.
                        continue;
                    }
                    string rtd = EmitTypeDesc(m.Signature.ReturnType);
                    string ptdVar = "nullptr";
                    int pc = m.Signature.ParameterTypes.Length;
                    if (pc > 0)
                    {
                        var ptdRefs = new List<string>(pc);
                        for (int pi = 0; pi < pc; pi++)
                            ptdRefs.Add("&" + EmitTypeDesc(m.Signature.ParameterTypes[pi]));
                        string ptdKey = string.Join(", ", ptdRefs);
                        if (!paramListCache.TryGetValue(ptdKey, out string? existingPtd))
                        {
                            existingPtd = NameFor("_rad_mptd_", ptdKey);
                            metaUnits[Bucket(ptdKey, metaCount)].AppendLine($"{shared} RadicalTypeDesc* const {existingPtd}[] = {{ {ptdKey} }};");
                            paramListCache[ptdKey] = existingPtd;
                        }
                        ptdVar = existingPtd;
                    }

                    string invPtrExpr = "nullptr";
                    uint directKind = 0u;
                    // A closed generic over reference types runs its shared owner's body
                    // (UnityEvent<Node, Node> runs UnityEvent<__Canon, __Canon>'s): when the
                    // closed method has none of its own, the row takes the owner's, as long as
                    // that body needs no runtime generic context.
                    MethodInfo bodyOf = m;
                    if (!CanEmitTypedInvoker(emitter, m) && SharedOwnerMethod(cls, m) is { } owned
                        && CanEmitTypedInvoker(emitter, owned))
                        bodyOf = owned;
                    if (CanEmitTypedInvoker(emitter, bodyOf))
                    {
                        string sym = emitter.RequireDefinedBodySymbol(bodyOf, "radical method table");
                        if (!bodyOf.IsStatic && !bodyOf.DeclaringClass.IsValueType
                            && bodyOf.Signature.ParameterTypes.Length == 0)
                        {
                            string recvCpp = MethodCompiler.ReceiverCppType(bodyOf.DeclaringClass);
                            bool directRecv = recvCpp.EndsWith("*", StringComparison.Ordinal)
                                && !recvCpp.StartsWith("const ", StringComparison.Ordinal);
                            if (directRecv && bodyOf.Signature.ReturnType.IsVoid)
                            {
                                // Zero-arg void instance method on a reference type: void(Dn2CppObject*).
                                invPtrExpr = $"reinterpret_cast<void*>(&{sym})";
                                directKind = 1u;
                            }
                            else if (directRecv && IsDirectBoolReturn(bodyOf.Signature.ReturnType)
                                && IsDirectBoolReturn(m.Signature.ReturnType))
                            {
                                // Zero-arg bool instance method on a reference type: int32_t(Dn2CppObject*).
                                invPtrExpr = $"reinterpret_cast<void*>(&{sym})";
                                directKind = 2u;
                            }
                            else if (directRecv && IsDirectObjReturn(bodyOf.Signature.ReturnType)
                                && IsDirectObjReturn(m.Signature.ReturnType))
                            {
                                // Zero-arg reference-returning instance method on a reference type: Dn2CppObject*(Dn2CppObject*).
                                invPtrExpr = $"reinterpret_cast<void*>(&{sym})";
                                directKind = 3u;
                            }
                        }
                        if (directKind == 0u)
                        {
                            if (!invokerOf.TryGetValue(sym, out string? invName))
                            {
                                invName = NameFor("_rad_inv_", sym);
                                invokerOf[sym] = invName;
                                invokers.Add((invName, sym, bodyOf));
                                if (!split) EmitTypedInvoker(sb, invName, sym, bodyOf, local: true);
                            }
                            invPtrExpr = $"reinterpret_cast<void*>(&{invName})";
                        }
                    }

                    ushort mParamCount = CheckedU16(pc, $"RadicalMethodDesc.param_count ({il2cppName}.{m.Name})");
                    ushort mFlags = CheckedU16((int)m.Attributes, $"RadicalMethodDesc.flags ({il2cppName}.{m.Name})");
                    ushort mIflags = CheckedU16((int)m.ImplAttributes, $"RadicalMethodDesc.iflags ({il2cppName}.{m.Name})");
                    methodRows.Add(
                        $"    {{ {RadicalCallIntrinsics.EscapeCppString(m.Name)}, &{rtd}, {ptdVar}, {invPtrExpr}, " +
                        $"{mParamCount}u, {mFlags}u, {mIflags}u, {(!m.IsStatic ? "1u" : "0u")}, {directKind}u }}");
                    mLocalIdx++;
                }

                string methodsVar = "nullptr";
                if (methodRows.Count > 0)
                {
                    methodsVar = $"_rad_methods_{cid}";
                    cu.AppendLine($"static const RadicalMethodDesc {methodsVar}[] = {{");
                    foreach (var row in methodRows) cu.AppendLine(row + ",");
                    cu.AppendLine("};");
                }

                string parentTiExpr = ParentTi(cls).Expr;

                // il2cpp_class_get_declaring_type: what finds nested classes (RuntimeInitializeOnLoads.json's
                // Outer/Inner, the PlayerLoop system types) and names them Outer/Inner.
                string declTiExpr = "nullptr";
                if (!cls.Handle.IsNil)
                {
                    var declHandle = cls.Module.Reader.GetTypeDefinition(cls.Handle).GetDeclaringType();
                    if (!declHandle.IsNil && tiByDef.TryGetValue((cls.Module.Reader, declHandle), out string? dti))
                        declTiExpr = dti;
                }

                string cctorExpr = "nullptr";
                string cctorDoneExpr = "nullptr";
                if (cls.IntrinsicCppName is null && !Compilation.ContainsCanonPlaceholder(cls)
                    && !Compilation.ContainsGenericVar(cls))
                {
                    // EmitCctorEnsures emits __ensure (and __done except for InvalidStaticCctor) for every compiled
                    // StaticCctor and every target in CctorEnsureTargets. Use those directly rather than
                    // InitializerGuard(cctorMethod), because IsInitializerTrigger() is false for .cctor itself.
                    if (cls.InvalidStaticCctor is { } icc && _compilation is not null
                        && _compilation.CctorEnsureTargets.Contains(icc))
                    {
                        cctorExpr = $"&{icc.CppName}__ensure";
                    }
                    else if (cls.StaticCctor is { } cc)
                    {
                        bool hasEnsure = _compilation is not null && _compilation.CctorEnsureTargets.Contains(cc);
                        if (!hasEnsure)
                        {
                            try
                            {
                                _ = emitter.RequireDefinedBodySymbol(cc, "radical cctor probe");
                                hasEnsure = true;
                            }
                            catch { }
                        }
                        if (hasEnsure)
                        {
                            cctorExpr = $"&{cc.CppName}__ensure";
                            cctorDoneExpr = $"&{cc.CppName}__done";
                        }
                    }
                    else if (cls.BodilessStaticCctor is { } bcc && _compilation is not null
                        && _compilation.CctorEnsureTargets.Contains(bcc))
                    {
                        cctorExpr = $"&{bcc.CppName}__ensure";
                        cctorDoneExpr = $"&{bcc.CppName}__done";
                    }
                }

                string instSizeExpr = "static_cast<int32_t>(sizeof(Dn2CppObject))";
                string valSizeExpr = "0";
                string valAlignExpr = "4u";
                string enumBaseExpr = "nullptr";
                if (cls.IsEnum)
                {
                    var underTd = TypeDesc.MakePrimitive(cls.EnumUnderlying);
                    string enumBaseVar = EmitTypeDesc(underTd);
                    enumBaseExpr = "&" + enumBaseVar;
                    string uCpp = StorageCppOfPrimitive(cls.EnumUnderlying);
                    instSizeExpr = $"static_cast<int32_t>(sizeof(Dn2CppObject) + sizeof({uCpp}))";
                    valSizeExpr = $"static_cast<int32_t>(sizeof({uCpp}))";
                    valAlignExpr = $"static_cast<uint32_t>(alignof({uCpp}))";
                }
                else if (cls.FullName == "System.Object")
                {
                    instSizeExpr = "static_cast<int32_t>(sizeof(Dn2CppObject))";
                }
                else if (TryStorageCppOfPrimitiveName(cls.FullName) is { } primCpp)
                {
                    instSizeExpr = $"static_cast<int32_t>(sizeof(Dn2CppObject) + sizeof({primCpp}))";
                    valSizeExpr = $"static_cast<int32_t>(sizeof({primCpp}))";
                    valAlignExpr = $"static_cast<uint32_t>(alignof({primCpp}))";
                }
                else if (cls.IsValueType && emitter.HasEmittedStruct(cls))
                {
                    instSizeExpr = $"static_cast<int32_t>(sizeof(Dn2CppObject) + sizeof({cls.CppStructName}))";
                    valSizeExpr = $"static_cast<int32_t>(sizeof({cls.CppStructName}))";
                    valAlignExpr = $"static_cast<uint32_t>(alignof({cls.CppStructName}))";
                }
                else if (!cls.IsValueType)
                {
                    // Opaque reference shells omit inherited fields such as m_CachedPtr.
                    var seen = new HashSet<ClassInfo>();
                    for (var b = cls; b is not null && seen.Add(b); b = b.BaseClass)
                    {
                        if (b.FullName == "System.Object") break;
                        if (!emitter.HasEmittedLayout(b) && !(b.IsDelegate && emitter.HasEmittedStruct(b))) continue;
                        instSizeExpr = $"static_cast<int32_t>(sizeof({b.CppStructName}))";
                        break;
                    }
                }

                uint ilFlags = 0u;
                if (!cls.Handle.IsNil)
                {
                    ilFlags = (uint)cls.Module.Reader.GetTypeDefinition(cls.Handle).Attributes;
                }
                // In IL2CPP, il2cpp_class_is_generic is true only for open generic definitions, not closed instantiations.
                bool isGeneric = IsOpenGenericClass(cls);
                string managedName = MetadataNameOf(cls);

                string clrFullName = ClrFullNameOf(cls);
                string clrFullExpr = clrFullName == il2cppName ? "nullptr" : RadicalCallIntrinsics.EscapeCppString(clrFullName);
                ushort asmIdx16 = CheckedU16(asmIdx, $"RadicalClassDesc.assembly_index ({asmName})");
                string cvar = $"_rad_cls_{cid}";
                cu.AppendLine($"{shared} RadicalClassDesc {cvar} = {{");
                cu.AppendLine($"    {tiExpr}, {RadicalCallIntrinsics.EscapeCppString(cls.Namespace ?? "")}, {RadicalCallIntrinsics.EscapeCppString(managedName)}, {RadicalCallIntrinsics.EscapeCppString(il2cppName)}, {clrFullExpr},");
                cu.AppendLine($"    {parentTiExpr}, {declTiExpr}, &{byvalVar}, {enumBaseExpr}, {fieldsVar}, {methodsVar}, {cctorExpr}, {cctorDoneExpr},");
                cu.AppendLine($"    {instSizeExpr}, {valSizeExpr}, {ilFlags}u, {fieldRows.Count}u, {methodRows.Count}u, static_cast<uint16_t>({valAlignExpr}), {asmIdx16}u,");
                cu.AppendLine($"    {((cls.IsValueType || cls.IsEnum) ? "true" : "false")}, {(cls.IsEnum ? "true" : "false")}, {(cls.IsAbstract ? "true" : "false")}, {(isGeneric ? "true" : "false")}");
                cu.AppendLine("};");
                classVars.Add("&" + cvar);
            }

            if (split)
                foreach (string cv in classVars) sb.AppendLine($"extern const RadicalClassDesc {cv[1..]};");
            string clsArrVar = $"_rad_asm_classes_{asmIdx}";
            sb.AppendLine($"static const RadicalClassDesc* const {clsArrVar}[] = {{ {string.Join(", ", classVars)} }};");
            string asmVar = $"_rad_asm_{asmIdx}";
            sb.AppendLine($"static const RadicalAssemblyDesc {asmVar} = {{ {RadicalCallIntrinsics.EscapeCppString(asmName)}, {RadicalCallIntrinsics.EscapeCppString(imgName)}, {clsArrVar}, {classVars.Count}u }};");
            asmVars.Add("&" + asmVar);
            asmIdx++;
        }

        // Emit per-thread reset helper for scalar C++ thread_local [ThreadStatic] fields so
        // il2cpp_thread_detach() clears them alongside GC-rooted thread-statics.
        sb.AppendLine("static void dn2cpp_radical_reset_thread_statics()");
        sb.AppendLine("{");
        var resetSeen = new HashSet<string>(StringComparer.Ordinal);
        foreach (var cls in emitter.Classes.ToList())
        {
            if (IsOpenGenericClass(cls) || !emitter.IsEmitted(cls)) continue;
            foreach (var f in cls.Fields)
            {
                if (f.IsThreadStatic && !f.IsGcRootedThreadStatic && emitter.HasEmittedStaticField(f)
                    && resetSeen.Add(f.CppStaticName))
                {
                    sb.AppendLine($"    {f.CppStaticName} = {{}};");
                }
            }
        }
        sb.AppendLine("}");
        sb.AppendLine();

        // Emit Stream::Read/Write vtable dispatch helpers and SerializationException TypeInfo for MS-NRBF.
        string streamReadFn = "nullptr";
        string streamWriteFn = "nullptr";
        var streamCls = emitter.Classes.FirstOrDefault(x => !IsOpenGenericClass(x) && x.FullName == "System.IO.Stream");
        if (streamCls is not null)
        {
            int PhysicalSlotOf(MethodInfo? m)
            {
                if (m is null || m.VtableSlot < 0) return -1;
                if (_compilation?.EmittedClassVtableLayout is not { } layout) return m.VtableSlot;
                try { return layout.Index(m.DeclaringClass, m.VtableSlot); }
                catch (InvalidOperationException) { return -1; }
            }
            var readSlotMethod = Compilation.StreamSyncSlot(streamCls, read: true);
            var writeSlotMethod = Compilation.StreamSyncSlot(streamCls, read: false);
            int readPhysSlot = PhysicalSlotOf(readSlotMethod);
            int writePhysSlot = PhysicalSlotOf(writeSlotMethod);
            if (readPhysSlot >= 0)
            {
                sb.AppendLine("static int32_t dn2cpp_radical_stream_read(Dn2CppObject* _s, Dn2CppArrayN* _buf, int32_t _off, int32_t _cnt)");
                sb.AppendLine("{");
                sb.AppendLine("    if (!_s || !_s->type || !_s->type->vtable) dn2cpp_throw_argument_null_param(\"serializationStream\");");
                sb.AppendLine($"    auto _fn = reinterpret_cast<int32_t(*)(Dn2CppObject*, Dn2CppArrayN*, int32_t, int32_t)>(const_cast<void*>(_s->type->vtable[{readPhysSlot}]));");
                sb.AppendLine("    return _fn(_s, _buf, _off, _cnt);");
                sb.AppendLine("}");
                streamReadFn = "&dn2cpp_radical_stream_read";
            }
            if (writePhysSlot >= 0)
            {
                sb.AppendLine("static void dn2cpp_radical_stream_write(Dn2CppObject* _s, Dn2CppArrayN* _buf, int32_t _off, int32_t _cnt)");
                sb.AppendLine("{");
                sb.AppendLine("    if (!_s || !_s->type || !_s->type->vtable) dn2cpp_throw_argument_null_param(\"serializationStream\");");
                sb.AppendLine($"    auto _fn = reinterpret_cast<void(*)(Dn2CppObject*, Dn2CppArrayN*, int32_t, int32_t)>(const_cast<void*>(_s->type->vtable[{writePhysSlot}]));");
                sb.AppendLine("    _fn(_s, _buf, _off, _cnt);");
                sb.AppendLine("}");
                streamWriteFn = "&dn2cpp_radical_stream_write";
            }
        }
        string serExTiExpr = "nullptr";
        var serExCls = emitter.Classes.FirstOrDefault(x => !IsOpenGenericClass(x) && x.FullName == "System.Runtime.Serialization.SerializationException");
        if (serExCls is not null)
        {
            try { serExTiExpr = emitter.TypeInfoRef(serExCls, "radical serialization exception"); }
            catch { serExTiExpr = "nullptr"; }
        }
        string eeExTiExpr = "nullptr";
        var eeExCls = emitter.Classes.FirstOrDefault(x => !IsOpenGenericClass(x) && x.FullName == "System.ExecutionEngineException");
        if (eeExCls is not null)
        {
            try { eeExTiExpr = emitter.TypeInfoRef(eeExCls, "radical execution engine exception"); }
            catch { eeExTiExpr = "nullptr"; }
        }
        sb.AppendLine();

        sb.AppendLine($"static const RadicalAssemblyDesc* const _rad_all_asms[] = {{ {(asmVars.Count > 0 ? string.Join(", ", asmVars) : "nullptr")} }};");
        sb.AppendLine($"static const RadicalModuleRegistration _rad_module_reg = {{ _rad_all_asms, {asmVars.Count}u, &dn2cpp_radical_init_runtime, &dn2cpp_radical_reset_thread_statics, {streamReadFn}, {streamWriteFn}, {serExTiExpr}, {eeExTiExpr} }};");
        sb.AppendLine("extern \"C\" void dn2cpp_radical_bootstrap_generated()");
        sb.AppendLine("{");
        sb.AppendLine("    dn2cpp_radical_register_module(&_rad_module_reg);");
        sb.AppendLine("}");

        if (split)
        {
            // Each unit declares what it uses from the others: the shared type descriptors, stub type-infos,
            // class descriptors and invokers its text names.
            var symbolRef = new System.Text.RegularExpressions.Regex(@"\b_rad_(td|sti|cls|inv|mptd|fattrs)_[0-9a-f]{16}(?:_\d+)?\b");
            string Declarations(string text)
            {
                var names = new SortedSet<string>(StringComparer.Ordinal);
                foreach (System.Text.RegularExpressions.Match m in symbolRef.Matches(text)) names.Add(m.Value);
                var d = new StringBuilder();
                foreach (string n in names)
                {
                    if (n.StartsWith("_rad_inv_", StringComparison.Ordinal))
                        d.AppendLine($"Dn2CppObject* {n}(Dn2CppObject*, Dn2CppObject**, const Dn2CppTypeInfo*);");
                    else if (n.StartsWith("_rad_mptd_", StringComparison.Ordinal))
                        d.AppendLine($"extern const RadicalTypeDesc* const {n}[];");
                    else if (n.StartsWith("_rad_fattrs_", StringComparison.Ordinal))
                        d.AppendLine($"extern const Dn2CppTypeInfo* const {n}[];");
                    else
                        d.AppendLine($"extern const {(n.StartsWith("_rad_td_", StringComparison.Ordinal) ? "RadicalTypeDesc" : n.StartsWith("_rad_sti_", StringComparison.Ordinal) ? "Dn2CppTypeInfo" : "RadicalClassDesc")} {n};");
                }
                return d.ToString();
            }
            for (int u = 0; u < metaCount; u++)
            {
                string body = metaUnits[u].ToString();
                File.WriteAllText(Path.Combine(_invokerUnitDir!, $"generated_radmeta_{u}.cpp"),
                    "// Auto-generated by RadicalDn2Cpp: class, field and method tables for il2cpp_api.h. Do not edit.\n"
                    + "#include \"generated.h\"\n\n" + Declarations(body) + "\n" + body);
            }
            int invCount = UnitCount(invokers.Count, InvokersPerUnit);
            var invUnits = new List<StringBuilder>();
            for (int u = 0; u < invCount; u++) invUnits.Add(new StringBuilder());
            foreach (var (name, sym, body) in invokers)
                EmitTypedInvoker(invUnits[Bucket(sym, invCount)], name, sym, body, local: false);
            for (int u = 0; u < invCount; u++)
            {
                File.WriteAllText(Path.Combine(_invokerUnitDir!, $"generated_radinv_{u}.cpp"),
                    "// Auto-generated by RadicalDn2Cpp: typed invokers for il2cpp_runtime_invoke. Do not edit.\n"
                    + "#include \"generated.h\"\n\n" + invUnits[u]);
            }
        }
    }

    private static string StorageCppOfPrimitive(PrimitiveTypeCode p) => p switch
    {
        PrimitiveTypeCode.Boolean => "uint8_t",
        PrimitiveTypeCode.Char => "uint16_t",
        PrimitiveTypeCode.SByte => "int8_t",
        PrimitiveTypeCode.Byte => "uint8_t",
        PrimitiveTypeCode.Int16 => "int16_t",
        PrimitiveTypeCode.UInt16 => "uint16_t",
        PrimitiveTypeCode.Int32 => "int32_t",
        PrimitiveTypeCode.UInt32 => "uint32_t",
        PrimitiveTypeCode.Int64 => "int64_t",
        PrimitiveTypeCode.UInt64 => "uint64_t",
        PrimitiveTypeCode.Single => "float",
        PrimitiveTypeCode.Double => "double",
        PrimitiveTypeCode.IntPtr => "intptr_t",
        PrimitiveTypeCode.UIntPtr => "uintptr_t",
        _ => "int32_t",
    };

    private static string? TryStorageCppOfPrimitiveName(string fullName) => fullName switch
    {
        "System.Boolean" => "uint8_t",
        "System.Char" => "uint16_t",
        "System.SByte" => "int8_t",
        "System.Byte" => "uint8_t",
        "System.Int16" => "int16_t",
        "System.UInt16" => "uint16_t",
        "System.Int32" => "int32_t",
        "System.UInt32" => "uint32_t",
        "System.Int64" => "int64_t",
        "System.UInt64" => "uint64_t",
        "System.Single" => "float",
        "System.Double" => "double",
        "System.IntPtr" => "intptr_t",
        "System.UIntPtr" => "uintptr_t",
        _ => null,
    };

    private static void EmitTypedInvoker(StringBuilder sb, string invName, string sym, MethodInfo m, bool local)
    {
        var sig = m.Signature;
        string retCpp = CppTypes.Of(sig.ReturnType);
        bool hasRet = !sig.ReturnType.IsVoid;

        sb.AppendLine($"{(local ? "static " : "")}Dn2CppObject* {invName}(Dn2CppObject* _self, Dn2CppObject** _args, const Dn2CppTypeInfo* _retTi)");
        sb.AppendLine("{");
        var callArgs = new List<string>();
        if (!m.IsStatic)
        {
            // Match the body's signature. An ordinary parameter can use an erased pointer
            // even when the instance method takes the managed layout (e.g. System.Exception).
            string thisCpp = MethodCompiler.ReceiverCppType(m.DeclaringClass);
            if (m.DeclaringClass.IsValueType)
                callArgs.Add($"reinterpret_cast<{thisCpp}>(reinterpret_cast<uint8_t*>(_self) + sizeof(Dn2CppObject))");
            else
                callArgs.Add($"reinterpret_cast<{thisCpp}>(_self)");
        }
        for (int i = 0; i < sig.ParameterTypes.Length; i++)
        {
            var pt = sig.ParameterTypes[i];
            string pCpp = CppTypes.Of(pt);
            if (pt.Kind == TypeKind.Primitive && pt.Primitive != PrimitiveTypeCode.String && pt.Primitive != PrimitiveTypeCode.Object)
            {
                string boxCpp = pt.Primitive switch
                {
                    PrimitiveTypeCode.Boolean => "uint8_t",
                    PrimitiveTypeCode.Char => "uint16_t",
                    PrimitiveTypeCode.SByte => "int8_t",
                    PrimitiveTypeCode.Byte => "uint8_t",
                    PrimitiveTypeCode.Int16 => "int16_t",
                    PrimitiveTypeCode.UInt16 => "uint16_t",
                    PrimitiveTypeCode.Int32 => "int32_t",
                    PrimitiveTypeCode.UInt32 => "uint32_t",
                    PrimitiveTypeCode.Int64 => "int64_t",
                    PrimitiveTypeCode.UInt64 => "uint64_t",
                    PrimitiveTypeCode.Single => "float",
                    PrimitiveTypeCode.Double => "double",
                    PrimitiveTypeCode.IntPtr => "intptr_t",
                    PrimitiveTypeCode.UIntPtr => "uintptr_t",
                    _ => pCpp,
                };
                callArgs.Add($"static_cast<{pCpp}>(*dn2cpp_boxed<{boxCpp}>(_args[{i}]))");
            }
            else if (pt.Kind == TypeKind.Class && pt.Class is not null && pt.Class.IsValueType && !pt.Class.IsEnum)
            {
                callArgs.Add($"*dn2cpp_boxed<{pCpp}>(_args[{i}])");
            }
            else if (pt.Kind == TypeKind.Class && pt.Class is not null && pt.Class.IsEnum)
            {
                callArgs.Add($"*dn2cpp_boxed<{pCpp}>(_args[{i}])");
            }
            else
            {
                callArgs.Add($"reinterpret_cast<{pCpp}>(_args[{i}])");
            }
        }

        string callExpr = $"{sym}({string.Join(", ", callArgs)})";
        if (!hasRet)
        {
            sb.AppendLine($"    {callExpr};");
            sb.AppendLine("    return nullptr;");
        }
        else if (retCpp.EndsWith("*", StringComparison.Ordinal))
        {
            sb.AppendLine($"    return reinterpret_cast<Dn2CppObject*>({callExpr});");
        }
        else
        {
            sb.AppendLine($"    auto _r = {callExpr};");
            sb.AppendLine("    return _retTi ? dn2cpp_box_by_handle(_retTi, &_r) : nullptr;");
        }
        sb.AppendLine("}");
    }

    private static string? ResolveCustomAttrTypeName(MetadataReader reader, CustomAttribute ca)
    {
        try
        {
            if (ca.Constructor.Kind == HandleKind.MemberReference)
            {
                var mr = reader.GetMemberReference((MemberReferenceHandle)ca.Constructor);
                if (mr.Parent.Kind == HandleKind.TypeReference)
                {
                    var tr = reader.GetTypeReference((TypeReferenceHandle)mr.Parent);
                    string ns = reader.GetString(tr.Namespace);
                    string nm = reader.GetString(tr.Name);
                    return string.IsNullOrEmpty(ns) ? nm : (ns + "." + nm);
                }
                if (mr.Parent.Kind == HandleKind.TypeDefinition)
                {
                    var td = reader.GetTypeDefinition((TypeDefinitionHandle)mr.Parent);
                    string ns = reader.GetString(td.Namespace);
                    string nm = reader.GetString(td.Name);
                    return string.IsNullOrEmpty(ns) ? nm : (ns + "." + nm);
                }
            }
            else if (ca.Constructor.Kind == HandleKind.MethodDefinition)
            {
                var md = reader.GetMethodDefinition((MethodDefinitionHandle)ca.Constructor);
                var td = reader.GetTypeDefinition(md.GetDeclaringType());
                string ns = reader.GetString(td.Namespace);
                string nm = reader.GetString(td.Name);
                return string.IsNullOrEmpty(ns) ? nm : (ns + "." + nm);
            }
        }
        catch { }
        return null;
    }
}

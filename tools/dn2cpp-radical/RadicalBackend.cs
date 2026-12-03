// RadicalBackend: dn2cpp IEmitBackend targeting Radical's il2cpp_api.h host ABI
// (both Windows GameAssembly.dll and PS Vita static eboot.bin).
using System.Reflection;
using System.Reflection.Metadata;
using System.Text;

namespace Dn2Cpp.Radical;

internal sealed class RadicalBackend : IEmitBackend
{
    private static readonly HashSet<string> s_unityMessages = new(StringComparer.Ordinal)
    {
        "Awake", "Start", "Update", "FixedUpdate", "LateUpdate",
        "OnEnable", "OnDisable", "OnDestroy",
        "OnPreCull", "OnPreRender", "OnPostRender", "OnRenderImage",
        "OnApplicationQuit", "OnApplicationPause", "OnApplicationFocus",
        "OnGUI", "Reset",
    };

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

    private readonly RadicalCallIntrinsics _callIntrinsics = new();
    private readonly bool _rootAllAppMethods;
    private readonly List<ClassInfo> _seededClasses = new();
    private readonly HashSet<ClassInfo> _seededListClasses = new();

    public RadicalBackend(bool rootAllAppMethods = true)
    {
        _rootAllAppMethods = rootAllAppMethods;
    }

    public string RuntimeHeader => "dn2cpp_radical.h";

    public ICallIntrinsics CallIntrinsics => _callIntrinsics;

    public bool ShouldSkipMethodBody(ClassInfo cls, MethodInfo m)
        => RadicalCallIntrinsics.IsRadicalInternalCall(cls, m);

    private static bool IsOpenGenericClass(ClassInfo cls)
        => cls.GenericArity > 0 && cls.Context.TypeArgs.Length == 0;

    private static bool IsClosedGenericClass(ClassInfo cls)
        => cls.Context.TypeArgs.Length > 0;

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
        => m.Signature.GenericParameterCount > 0 && m.Context.MethodArgs.Length == 0;

    private static bool InheritsFrom(ClassInfo cls, string baseFullName)
    {
        for (ClassInfo? cur = cls; cur is not null; cur = cur.BaseClass)
        {
            if (cur.FullName == baseFullName) return true;
        }
        return false;
    }

    public IEnumerable<ClassInfo> ExternallyAllocatedClasses(Compilation c)
    {
        _seededClasses.Clear();
        _seededListClasses.Clear();
        var yielded = new HashSet<ClassInfo>();
        var worklist = new Queue<ClassInfo>();
        foreach (var cls in c.Classes.ToList())
        {
            if (IsOpenGenericClass(cls) || cls.IsInterface) continue;
            string asmName = cls.Module.AssemblyName ?? "";
            if (RadicalCallIntrinsics.IsCoreLibOrBcl(asmName)) continue;

            bool isUnityModule = asmName.StartsWith("UnityEngine", StringComparison.OrdinalIgnoreCase);
            bool isUnityCore = s_unityEngineCoreClasses.Contains(cls.FullName);
            bool isGameScript = !isUnityModule && (
                InheritsFrom(cls, "UnityEngine.MonoBehaviour")
                || InheritsFrom(cls, "UnityEngine.ScriptableObject")
                || (_rootAllAppMethods && cls.Module == c.AppModule && !cls.IsAbstract));

            if (isUnityCore || isGameScript)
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
        while (worklist.Count > 0)
        {
            var cur = worklist.Dequeue();
            for (ClassInfo? walk = cur; walk is not null; walk = walk.BaseClass)
            {
                if (IsOpenGenericClass(walk) || walk.IsInterface) break;
                if (RadicalCallIntrinsics.IsCoreLibOrBcl(walk.Module.AssemblyName ?? "")) break;
                if (!scanned.Add(walk)) break;
                foreach (var f in walk.Fields)
                {
                    if (f.IsStatic || f.IsLiteral) continue;
                    var ft = f.Type;
                    if (ft.Kind == TypeKind.SZArray && ft.Element is not null) ft = ft.Element;
                    if (ft.Kind != TypeKind.Class || ft.Class is not { } fc || IsOpenGenericClass(fc) || fc.IsInterface)
                        continue;
                    if (IsClosedGenericList(fc))
                    {
                        _seededListClasses.Add(fc);
                        if (yielded.Add(fc))
                            yield return fc;
                        // If T in List<T> is a non-CoreLib [Serializable] class, scan/root it too.
                        var elem = fc.Context.TypeArgs[0];
                        if (elem.Kind == TypeKind.Class && elem.Class is { } ec
                            && !IsOpenGenericClass(ec) && !ec.IsInterface
                            && !RadicalCallIntrinsics.IsCoreLibOrBcl(ec.Module.AssemblyName ?? "")
                            && !ec.Handle.IsNil
                            && ((uint)ec.Module.Reader.GetTypeDefinition(ec.Handle).Attributes & 0x2000u) != 0)
                        {
                            if (!scanned.Contains(ec)) worklist.Enqueue(ec);
                            if (!ec.IsAbstract && yielded.Add(ec)) yield return ec;
                        }
                    }
                    else if (!RadicalCallIntrinsics.IsCoreLibOrBcl(fc.Module.AssemblyName ?? "")
                             && !fc.Handle.IsNil
                             && ((uint)fc.Module.Reader.GetTypeDefinition(fc.Handle).Attributes & 0x2000u) != 0)
                    {
                        if (!scanned.Contains(fc)) worklist.Enqueue(fc);
                        if (!fc.IsAbstract && yielded.Add(fc)) yield return fc;
                    }
                }
            }
        }
    }

    public IEnumerable<MethodInfo> AdditionalRootMethods(Compilation c)
    {
        foreach (var cls in c.Classes.ToList())
        {
            if (IsOpenGenericClass(cls) || cls.IsInterface) continue;
            string asmName = cls.Module.AssemblyName ?? "";
            if (RadicalCallIntrinsics.IsCoreLibOrBcl(asmName))
            {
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

            bool isUnityModule = asmName.StartsWith("UnityEngine", StringComparison.OrdinalIgnoreCase);
            bool isMonoBehaviour = !isUnityModule && InheritsFrom(cls, "UnityEngine.MonoBehaviour");
            bool isAppModule = _rootAllAppMethods && cls.Module == c.AppModule;
            bool isUnityCore = s_unityEngineCoreClasses.Contains(cls.FullName);

            foreach (var m in cls.Methods.ToList())
            {
                if (IsOpenGenericMethod(m) || m.Rva == 0) continue;
                if (ShouldSkipMethodBody(cls, m)) continue;

                bool isEngineInit = cls.FullName == "UnityEngine.UnitySynchronizationContext"
                    && m.Name == "InitializeSynchronizationContext";
                bool keep = isAppModule
                    || isEngineInit
                    || (isMonoBehaviour && (s_unityMessages.Contains(m.Name) || (m.Name == ".ctor" && m.Signature.ParameterTypes.Length == 0)))
                    || (isUnityCore && m.Name == ".ctor" && m.Signature.ParameterTypes.Length == 0);
                if (keep)
                    yield return m;
            }
        }
    }

    public IEnumerable<ClassInfo> AttributeReadClasses(Compilation c)
    {
        foreach (var cls in c.Classes.ToList())
        {
            if (IsOpenGenericClass(cls)) continue;
            string asmName = cls.Module.AssemblyName ?? "";
            if (RadicalCallIntrinsics.IsCoreLibOrBcl(asmName)) continue;
            if (!asmName.StartsWith("UnityEngine", StringComparison.OrdinalIgnoreCase))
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
            try { return emitter.TypeInfoRef(tc, "radical metadata"); }
            catch { return "nullptr"; }
        }
        return "nullptr";
    }

    internal static string FullNameOf(TypeDesc t)
    {
        if (t.Kind == TypeKind.ByRef && t.Element is not null) return FullNameOf(t.Element) + "&";
        if (t.Kind == TypeKind.Pointer && t.Element is not null) return FullNameOf(t.Element) + "*";
        if (t.Kind == TypeKind.SZArray && t.Element is not null) return FullNameOf(t.Element) + "[]";
        if (t.Kind == TypeKind.MDArray && t.Element is not null) return FullNameOf(t.Element) + "[" + new string(',', Math.Max(0, t.Rank - 1)) + "]";
        if (t.Kind == TypeKind.Class && t.Class is not null) return t.Class.FullName.Replace('+', '/');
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

    private static bool CanEmitTypedInvoker(CppEmitter emitter, MethodInfo m)
    {
        if (m.Rva == 0 || IsOpenGenericMethod(m) || m.Emittable.RgctxParam) return false;
        if (IsOpenGenericClass(m.DeclaringClass) || m.DeclaringClass.IsInterface) return false;
        if (m.DeclaringClass.IsValueType && CoreIntrinsics.SpecialTypeCppName(m.DeclaringClass.FullName) is not null) return false;
        if (RadicalCallIntrinsics.IsRadicalInternalCall(m.DeclaringClass, m)) return false;
        try
        {
            _ = emitter.RequireDefinedBodySymbol(m, "radical invoker probe");
            _ = CppTypes.Of(m.Signature.ReturnType);
            foreach (var p in m.Signature.ParameterTypes)
            {
                if (p.Kind == TypeKind.ByRef || p.Kind == TypeKind.Pointer) return false;
                _ = CppTypes.Of(p);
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
        int stubTiId = 0;
        foreach (var cls in emitter.Classes.ToList())
        {
            if (IsOpenGenericClass(cls)) continue;
            string asmName = cls.Module.AssemblyName ?? "unknown";
            bool isCore = RadicalCallIntrinsics.IsCoreLibOrBcl(asmName);
            if (isCore && cls.FullName != "System.Object" && cls.FullName != "System.String"
                && cls.FullName != "System.Exception" && cls.FullName != "System.ValueType"
                && !IsClosedGenericList(cls))
                continue;

            string tiExpr = "nullptr";
            try { tiExpr = emitter.TypeInfoRef(cls, "radical class table"); }
            catch { tiExpr = "nullptr"; }
            if (tiExpr == "nullptr")
            {
                bool hasIcall = cls.Methods.Any(m => RadicalCallIntrinsics.IsRadicalInternalCall(cls, m));
                bool isUnityOrCore = asmName.StartsWith("UnityEngine", StringComparison.OrdinalIgnoreCase)
                    || s_unityEngineCoreClasses.Contains(cls.FullName)
                    || emitter.IsAppModuleClass(cls);
                if (!hasIcall && !isUnityOrCore) continue;
                string stubName = $"_rad_stub_ti_{stubTiId++}";
                sb.AppendLine($"static const Dn2CppTypeInfo {stubName} = {{ {RadicalCallIntrinsics.EscapeCppString(cls.FullName.Replace('+', '/'))} }};");
                tiExpr = "&" + stubName;
            }

            tiByClass[cls] = tiExpr;
            tiByFullName.TryAdd(cls.FullName, tiExpr);
            if (!byAssembly.TryGetValue(asmName, out var list))
            {
                list = new List<ClassInfo>();
                byAssembly[asmName] = list;
            }
            list.Add(cls);
        }

        int tdId = 0;
        var typeDescCache = new Dictionary<string, string>(StringComparer.Ordinal);
        string EmitTypeDesc(TypeDesc td)
        {
            string tiExpr = TypeInfoExprForTypeDesc(emitter, td);
            int te = Il2CppTypeEnumOf(td);
            bool byref = td.Kind == TypeKind.ByRef;
            string fn = FullNameOf(td);
            string key = $"{tiExpr}|{te}|{(byref ? 1 : 0)}|{fn}";
            if (typeDescCache.TryGetValue(key, out string? existing)) return existing;
            string varName = $"_rad_td_{tdId++}";
            sb.AppendLine($"static const RadicalTypeDesc {varName} = {{ {tiExpr}, {te}, {(byref ? "true" : "false")}, {RadicalCallIntrinsics.EscapeCppString(fn)} }};");
            typeDescCache[key] = varName;
            return varName;
        }

        int clsId = 0;
        int invId = 0;
        var asmVars = new List<string>();
        int asmIdx = 0;

        foreach (var kv in byAssembly)
        {
            string asmName = kv.Key;
            string imgName = asmName.EndsWith(".dll", StringComparison.OrdinalIgnoreCase) ? asmName : (asmName + ".dll");
            var classVars = new List<string>();

            foreach (var cls in kv.Value)
            {
                int cid = clsId++;
                string tiExpr = tiByClass[cls];
                string byvalVar = $"_rad_td_cls_{cid}";
                int clsEnum = cls.FullName == "System.String" ? 0x0e
                    : cls.FullName == "System.Object" ? 0x1c
                    : IsClosedGenericClass(cls) ? 0x15
                    : (cls.IsValueType || cls.IsEnum) ? 0x11 : 0x12;
                sb.AppendLine($"static const RadicalTypeDesc {byvalVar} = {{ {tiExpr}, {clsEnum}, false, {RadicalCallIntrinsics.EscapeCppString(cls.FullName.Replace('+', '/'))} }};");

                // Emit fields table (instance + static).
                var fieldRows = new List<string>();
                int fAttrIdx = 0;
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
                            string av = $"_rad_fattrs_{cid}_{fAttrIdx++}";
                            sb.AppendLine($"static const Dn2CppTypeInfo* const {av}[] = {{ {string.Join(", ", attrTis)} }};");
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

                    fieldRows.Add(
                        $"    {{ {RadicalCallIntrinsics.EscapeCppString(f.Name)}, &{ftd}, {tiExpr}, {offsetExpr}, " +
                        $"{(int)f.Attributes}, {staticAddrExpr}, {attrPtr}, {attrCount}u }}");
                }

                string fieldsVar = "nullptr";
                if (fieldRows.Count > 0)
                {
                    fieldsVar = $"_rad_fields_{cid}";
                    sb.AppendLine($"static const RadicalFieldDesc {fieldsVar}[] = {{");
                    foreach (var row in fieldRows) sb.AppendLine(row + ",");
                    sb.AppendLine("};");
                }

                // Emit methods table + typed invoker thunks.
                var methodRows = new List<string>();
                int mLocalIdx = 0;
                foreach (var m in cls.Methods)
                {
                    if (IsOpenGenericMethod(m)) continue;
                    string rtd = EmitTypeDesc(m.Signature.ReturnType);
                    string ptdVar = "nullptr";
                    string ptiVar = "nullptr";
                    int pc = m.Signature.ParameterTypes.Length;
                    if (pc > 0)
                    {
                        var ptdRefs = new List<string>(pc);
                        var ptiRefs = new List<string>(pc);
                        for (int pi = 0; pi < pc; pi++)
                        {
                            ptdRefs.Add("&" + EmitTypeDesc(m.Signature.ParameterTypes[pi]));
                            ptiRefs.Add(TypeInfoExprForTypeDesc(emitter, m.Signature.ParameterTypes[pi]));
                        }
                        ptdVar = $"_rad_mptd_{cid}_{mLocalIdx}";
                        ptiVar = $"_rad_mpti_{cid}_{mLocalIdx}";
                        sb.AppendLine($"static const RadicalTypeDesc* const {ptdVar}[] = {{ {string.Join(", ", ptdRefs)} }};");
                        sb.AppendLine($"static const Dn2CppTypeInfo* const {ptiVar}[] = {{ {string.Join(", ", ptiRefs)} }};");
                    }

                    string fnPtrExpr = "nullptr";
                    string invPtrExpr = "nullptr";
                    if (CanEmitTypedInvoker(emitter, m))
                    {
                        string sym = emitter.RequireDefinedBodySymbol(m, "radical method table");
                        string invName = $"_rad_inv_{invId++}";
                        EmitTypedInvoker(sb, invName, sym, m);
                        fnPtrExpr = $"reinterpret_cast<void*>(&{sym})";
                        invPtrExpr = $"reinterpret_cast<void*>(&{invName})";
                    }

                    string retTiExpr = TypeInfoExprForTypeDesc(emitter, m.Signature.ReturnType);
                    methodRows.Add(
                        $"    {{ {RadicalCallIntrinsics.EscapeCppString(m.Name)}, {tiExpr}, &{rtd}, {ptdVar}, {pc}u, " +
                        $"{(uint)m.Attributes}u, {(uint)m.ImplAttributes}u, {(!m.IsStatic ? "true" : "false")}, " +
                        $"{fnPtrExpr}, {invPtrExpr}, {retTiExpr}, {ptiVar} }}");
                    mLocalIdx++;
                }

                string methodsVar = "nullptr";
                if (methodRows.Count > 0)
                {
                    methodsVar = $"_rad_methods_{cid}";
                    sb.AppendLine($"static const RadicalMethodDesc {methodsVar}[] = {{");
                    foreach (var row in methodRows) sb.AppendLine(row + ",");
                    sb.AppendLine("};");
                }

                string parentTiExpr = "nullptr";
                if (cls.BaseClass is not null && !IsOpenGenericClass(cls.BaseClass))
                {
                    if (tiByClass.TryGetValue(cls.BaseClass, out string? pti)) parentTiExpr = pti;
                    else
                    {
                        try { parentTiExpr = emitter.TypeInfoRef(cls.BaseClass, "radical parent ti"); }
                        catch { parentTiExpr = "nullptr"; }
                    }
                }
                else if (!cls.IsInterface && cls.FullName != "System.Object")
                {
                    parentTiExpr = "&dn2cpp_object_type";
                }

                string declTiExpr = "nullptr";
                int plusIdx = cls.FullName.LastIndexOf('+');
                if (plusIdx > 0 && tiByFullName.TryGetValue(cls.FullName[..plusIdx], out string? dti))
                    declTiExpr = dti;

                string cctorExpr = "nullptr";
                var cctorMethod = cls.Methods.FirstOrDefault(x => x.Name == ".cctor");
                if (cctorMethod is not null && emitter.InitializerGuard(cctorMethod) is { } guard)
                    cctorExpr = $"&{guard}";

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
                else if (emitter.HasEmittedStruct(cls))
                {
                    if (cls.IsValueType)
                    {
                        instSizeExpr = $"static_cast<int32_t>(sizeof(Dn2CppObject) + sizeof({cls.CppStructName}))";
                        valSizeExpr = $"static_cast<int32_t>(sizeof({cls.CppStructName}))";
                        valAlignExpr = $"static_cast<uint32_t>(alignof({cls.CppStructName}))";
                    }
                    else
                    {
                        instSizeExpr = $"static_cast<int32_t>(sizeof({cls.CppStructName}))";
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

                string cvar = $"_rad_cls_{cid}";
                sb.AppendLine($"static const RadicalClassDesc {cvar} = {{");
                sb.AppendLine($"    {tiExpr}, {RadicalCallIntrinsics.EscapeCppString(asmName)}, {RadicalCallIntrinsics.EscapeCppString(imgName)},");
                sb.AppendLine($"    {RadicalCallIntrinsics.EscapeCppString(cls.Namespace ?? "")}, {RadicalCallIntrinsics.EscapeCppString(managedName)}, {RadicalCallIntrinsics.EscapeCppString(cls.FullName.Replace('+', '/'))},");
                sb.AppendLine($"    {parentTiExpr}, {declTiExpr}, nullptr, &{byvalVar}, {enumBaseExpr},");
                sb.AppendLine($"    {instSizeExpr}, {valSizeExpr}, {valAlignExpr}, 0, {ilFlags}u,");
                sb.AppendLine($"    {((cls.IsValueType || cls.IsEnum) ? "true" : "false")}, {(cls.IsEnum ? "true" : "false")}, {(cls.IsAbstract ? "true" : "false")}, {(isGeneric ? "true" : "false")}, 0u,");
                sb.AppendLine($"    {fieldsVar}, {fieldRows.Count}u, {methodsVar}, {methodRows.Count}u, {cctorExpr}");
                sb.AppendLine("};");
                classVars.Add("&" + cvar);
            }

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

        sb.AppendLine($"static const RadicalAssemblyDesc* const _rad_all_asms[] = {{ {(asmVars.Count > 0 ? string.Join(", ", asmVars) : "nullptr")} }};");
        sb.AppendLine($"static const RadicalModuleRegistration _rad_module_reg = {{ _rad_all_asms, {asmVars.Count}u, &dn2cpp_radical_init_runtime, &dn2cpp_radical_reset_thread_statics }};");
        sb.AppendLine("extern \"C\" void dn2cpp_radical_bootstrap_generated()");
        sb.AppendLine("{");
        sb.AppendLine("    dn2cpp_radical_register_module(&_rad_module_reg);");
        sb.AppendLine("}");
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

    private static void EmitTypedInvoker(StringBuilder sb, string invName, string sym, MethodInfo m)
    {
        var sig = m.Signature;
        string retCpp = CppTypes.Of(sig.ReturnType);
        bool hasRet = !sig.ReturnType.IsVoid;

        sb.AppendLine($"static Dn2CppObject* {invName}(void*, Dn2CppObject* _self, Dn2CppObject** _args, const Dn2CppTypeInfo* _retTi)");
        sb.AppendLine("{");
        var callArgs = new List<string>();
        if (!m.IsStatic)
        {
            string declCpp = CppTypes.Of(TypeDesc.MakeClass(m.DeclaringClass));
            string thisCpp = m.DeclaringClass.IsValueType ? (declCpp + "*") : declCpp;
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

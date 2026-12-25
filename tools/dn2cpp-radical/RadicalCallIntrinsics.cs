// RadicalCallIntrinsics: lowers non-CoreLib MethodImplAttributes.InternalCall
// declarations (UnityEngine.*, Radical.QuadBatch, etc.) directly to shared
// per-icall cached slots resolved via dn2cpp_radical_resolve_icall_slot(),
// and lowers bit-exact UnityEngine.Mathf primitives directly to single-precision
// C++ / <cmath> expressions (avoiding double promotion and out-of-line calls).
using System.Collections.Concurrent;
using System.Reflection;
using System.Reflection.Metadata;
using System.Text;

namespace Dn2Cpp.Radical;

internal sealed class RadicalCallIntrinsics : ICallIntrinsics
{
    internal ConcurrentDictionary<string, byte> EmittedIcalls { get; } = new(StringComparer.Ordinal);

    internal static string IcallSlotName(string icallName)
        => "_rad_icall_" + RadicalBackend.StableId(icallName);

    internal static bool IsCoreLibOrBcl(string? assemblyName)
    {
        if (string.IsNullOrEmpty(assemblyName)) return false;
        return assemblyName.Equals("System.Private.CoreLib", StringComparison.OrdinalIgnoreCase)
            || assemblyName.Equals("Dn2Cpp.Runtime", StringComparison.OrdinalIgnoreCase)
            || assemblyName.Equals("mscorlib", StringComparison.OrdinalIgnoreCase)
            || assemblyName.Equals("netstandard", StringComparison.OrdinalIgnoreCase)
            || assemblyName.Equals("System", StringComparison.OrdinalIgnoreCase)
            || assemblyName.Equals("System.Runtime", StringComparison.OrdinalIgnoreCase)
            || assemblyName.StartsWith("System.", StringComparison.OrdinalIgnoreCase)
            || assemblyName.StartsWith("Microsoft.", StringComparison.OrdinalIgnoreCase);
    }

    internal static bool IsRadicalInternalCall(ClassInfo cls, MethodInfo m)
    {
        if ((m.ImplAttributes & MethodImplAttributes.InternalCall) == 0)
            return false;
        if (m.Rva != 0)
            return false;
        return !IsCoreLibOrBcl(cls.Module.AssemblyName);
    }

    internal static string IcallFullName(MethodInfo m)
    {
        // Cecil/IL2CPP format matching Radical's managed::method_full_name:
        // Nested types joined by '/', full parameter list in parens.
        string clsName = RadicalBackend.Il2CppNameOf(m.DeclaringClass);
        var ps = m.Signature.ParameterTypes;
        if (ps.Length == 0) return clsName + "::" + m.Name + "()";
        var sb = new StringBuilder();
        sb.Append(clsName).Append("::").Append(m.Name).Append('(');
        for (int i = 0; i < ps.Length; i++)
        {
            if (i > 0) sb.Append(',');
            sb.Append(RadicalBackend.FullNameOf(ps[i]));
        }
        sb.Append(')');
        return sb.ToString();
    }

    private static string IcallCppParamType(TypeDesc t)
    {
        if (t.Kind == TypeKind.Primitive)
        {
            return t.Primitive switch
            {
                PrimitiveTypeCode.Void => "void",
                PrimitiveTypeCode.Boolean => "bool",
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
                PrimitiveTypeCode.String => "Dn2CppString*",
                PrimitiveTypeCode.Object => "Dn2CppObject*",
                _ => CppTypes.Of(t),
            };
        }
        return CppTypes.Of(t);
    }

    private static string MarshalArgExpr(StackEntry entry, TypeDesc paramType, string targetCpp)
    {
        if (paramType.Kind == TypeKind.Primitive && paramType.Primitive == PrimitiveTypeCode.Boolean)
            return $"(({entry.Expr}) != 0)";
        if (targetCpp.EndsWith("*", StringComparison.Ordinal))
            return $"reinterpret_cast<{targetCpp}>({entry.Expr})";
        if (entry.Kind == StackKind.Struct)
            return entry.Expr;
        return $"static_cast<{targetCpp}>({entry.Expr})";
    }

    private static bool IsBinaryFormatterSerialize(MethodInfo callee) =>
        !callee.IsStatic
        && callee.DeclaringClass.FullName == "System.Runtime.Serialization.Formatters.Binary.BinaryFormatter"
        && callee.Name == "Serialize" && callee.Signature.ParameterTypes.Length is 2 or 3;

    private static bool IsBinaryFormatterDeserialize(MethodInfo callee) =>
        !callee.IsStatic
        && callee.DeclaringClass.FullName == "System.Runtime.Serialization.Formatters.Binary.BinaryFormatter"
        && callee.Name is "Deserialize" or "UnsafeDeserialize"
        && callee.Signature.ParameterTypes.Length is 1 or 2
        && !callee.Signature.ReturnType.IsVoid;

    private static void EmitBinaryFormatterCall(MethodCompiler mc, MethodInfo callee, bool isCallvirt)
    {
        var ps = callee.Signature.ParameterTypes;
        if (IsBinaryFormatterSerialize(callee))
        {
            StackEntry? headers = ps.Length == 3 ? mc.Pop() : null;
            StackEntry graph = mc.Pop();
            StackEntry stream = mc.Pop();
            StackEntry recv = mc.Pop();

            var sb = new StringBuilder();
            sb.Append("{ Dn2CppObject* _bf_self = reinterpret_cast<Dn2CppObject*>(").Append(recv.Expr).Append("); ");
            sb.Append("Dn2CppObject* _bf_stream = reinterpret_cast<Dn2CppObject*>(").Append(stream.Expr).Append("); ");
            sb.Append("Dn2CppObject* _bf_graph = reinterpret_cast<Dn2CppObject*>(").Append(graph.Expr).Append("); ");
            if (headers is not null)
                sb.Append("(void)(").Append(headers.Expr).Append("); ");
            if (isCallvirt)
                sb.Append("dn2cpp_null_check(_bf_self); ");
            sb.Append("dn2cpp_radical_bf_serialize(_bf_stream, _bf_graph); }");
            mc.Emit(sb.ToString());
            return;
        }

        {
            StackEntry? handler = ps.Length == 2 ? mc.Pop() : null;
            StackEntry stream = mc.Pop();
            StackEntry recv = mc.Pop();

            var sb = new StringBuilder();
            sb.Append("([&]() -> Dn2CppObject* { ");
            sb.Append("Dn2CppObject* _bf_self = reinterpret_cast<Dn2CppObject*>(").Append(recv.Expr).Append("); ");
            sb.Append("Dn2CppObject* _bf_stream = reinterpret_cast<Dn2CppObject*>(").Append(stream.Expr).Append("); ");
            if (handler is not null)
                sb.Append("(void)(").Append(handler.Expr).Append("); ");
            if (isCallvirt)
                sb.Append("dn2cpp_null_check(_bf_self); ");
            sb.Append("return dn2cpp_radical_bf_deserialize(_bf_stream); }())");
            mc.Push(StackKind.Ref, "Dn2CppObject*", sb.ToString());
        }
    }

    // Bit-exact UnityEngine.Mathf intrinsics:
    //
    // Unity's UnityEngine.CoreModule implements Mathf.Sqrt/Floor/Ceil/Round/*ToInt as
    // `(float)System.Math.X((double)f)` (double-precision conversion + libm + narrowing),
    // and leaves Mathf.Clamp/Clamp01/Lerp/InverseLerp (and Sign in older Unity) as
    // out-of-line cross-TU calls.
    //
    // Only methods that are mathematically AND empirically bit-identical to Unity's IL
    // across all 2^32 float32 inputs (including NaN, -0.0f, +/-Inf, subnormals, ties-to-even,
    // and Unity's exact NaN/min>max branch semantics) are lowered here.
    // Transcendentals (Sin/Cos/Tan/Asin/Acos/Atan/Atan2/Pow/Exp/Log/Log10) are intentionally
    // NOT lowered to float libm because single-precision libm differs by 1 ULP from
    // `(float)double_op((double)x)` and would break PC/Vita route determinism.
    private static bool IsPrimitive(TypeDesc t, PrimitiveTypeCode code)
        => t.Kind == TypeKind.Primitive && t.Primitive == code;

    private static Action<MethodCompiler>? TryResolveUnityMathf(MethodInfo callee)
    {
        if (!callee.IsStatic
            || callee.DeclaringClass.FullName != "UnityEngine.Mathf"
            || callee.Signature.GenericParameterCount != 0
            || (callee.ImplAttributes & MethodImplAttributes.InternalCall) != 0
            || callee.Rva == 0)
            return null;

        var sig = callee.Signature;
        var ps = sig.ParameterTypes;
        var ret = sig.ReturnType;

        // 1-arg float -> float
        if (ps.Length == 1 && IsPrimitive(ps[0], PrimitiveTypeCode.Single) && IsPrimitive(ret, PrimitiveTypeCode.Single))
        {
            switch (callee.Name)
            {
                case "Sqrt":
                    return mc => EmitMathfUnaryFloat(mc, "std::sqrt");
                case "Floor":
                    return mc => EmitMathfUnaryFloat(mc, "std::floor");
                case "Ceil":
                    return mc => EmitMathfUnaryFloat(mc, "std::ceil");
                case "Round":
                    return mc => EmitMathfUnaryFloat(mc, "std::nearbyint");
                case "Abs":
                    return mc => EmitMathfUnaryFloat(mc, "std::fabs");
                case "Clamp01":
                    return EmitMathfClamp01;
                case "Sign":
                    return EmitMathfSign;
                default:
                    return null;
            }
        }

        // 1-arg float -> int32
        if (ps.Length == 1 && IsPrimitive(ps[0], PrimitiveTypeCode.Single) && IsPrimitive(ret, PrimitiveTypeCode.Int32))
        {
            return callee.Name switch
            {
                "FloorToInt" => mc => EmitMathfRoundToInt(mc, "std::floor"),
                "CeilToInt" => mc => EmitMathfRoundToInt(mc, "std::ceil"),
                "RoundToInt" => mc => EmitMathfRoundToInt(mc, "std::nearbyint"),
                _ => null,
            };
        }

        // 1-arg int32 -> int32
        if (ps.Length == 1 && IsPrimitive(ps[0], PrimitiveTypeCode.Int32) && IsPrimitive(ret, PrimitiveTypeCode.Int32))
        {
            if (callee.Name == "Abs")
                return mc =>
                {
                    var a = mc.Pop();
                    mc.Push(StackKind.I4, "int32_t", $"dn2cpp_math_abs_int(static_cast<int32_t>({a.Expr}))");
                };
            return null;
        }

        // 2-arg float -> float (Unity IL: a < b ? a : b and a > b ? a : b, NOT System.Math.Min/Max)
        if (ps.Length == 2
            && IsPrimitive(ps[0], PrimitiveTypeCode.Single)
            && IsPrimitive(ps[1], PrimitiveTypeCode.Single)
            && IsPrimitive(ret, PrimitiveTypeCode.Single))
        {
            return callee.Name switch
            {
                "Min" => mc => EmitMathfMinMax(mc, isFloat: true, isMax: false),
                "Max" => mc => EmitMathfMinMax(mc, isFloat: true, isMax: true),
                _ => null,
            };
        }

        // 2-arg int32 -> int32
        if (ps.Length == 2
            && IsPrimitive(ps[0], PrimitiveTypeCode.Int32)
            && IsPrimitive(ps[1], PrimitiveTypeCode.Int32)
            && IsPrimitive(ret, PrimitiveTypeCode.Int32))
        {
            return callee.Name switch
            {
                "Min" => mc => EmitMathfMinMax(mc, isFloat: false, isMax: false),
                "Max" => mc => EmitMathfMinMax(mc, isFloat: false, isMax: true),
                _ => null,
            };
        }

        // 3-arg float -> float
        if (ps.Length == 3
            && IsPrimitive(ps[0], PrimitiveTypeCode.Single)
            && IsPrimitive(ps[1], PrimitiveTypeCode.Single)
            && IsPrimitive(ps[2], PrimitiveTypeCode.Single)
            && IsPrimitive(ret, PrimitiveTypeCode.Single))
        {
            return callee.Name switch
            {
                "Clamp" => mc => EmitMathfClamp(mc, isFloat: true),
                "Lerp" => mc => EmitMathfLerp(mc, clamped: true),
                "LerpUnclamped" => mc => EmitMathfLerp(mc, clamped: false),
                "InverseLerp" => EmitMathfInverseLerp,
                _ => null,
            };
        }

        // 3-arg int32 -> int32
        if (ps.Length == 3
            && IsPrimitive(ps[0], PrimitiveTypeCode.Int32)
            && IsPrimitive(ps[1], PrimitiveTypeCode.Int32)
            && IsPrimitive(ps[2], PrimitiveTypeCode.Int32)
            && IsPrimitive(ret, PrimitiveTypeCode.Int32))
        {
            if (callee.Name == "Clamp")
                return mc => EmitMathfClamp(mc, isFloat: false);
            return null;
        }

        return null;
    }

    private static void EmitMathfUnaryFloat(MethodCompiler mc, string cppFunc)
    {
        var a = mc.Pop();
        mc.Push(StackKind.R8, "float", $"{cppFunc}(static_cast<float>({a.Expr}))");
    }

    private static void EmitMathfRoundToInt(MethodCompiler mc, string cppFunc)
    {
        var a = mc.Pop();
        mc.Push(StackKind.I4, "int32_t",
            $"dn2cpp_convert_to_integer_native<int32_t>({cppFunc}(static_cast<float>({a.Expr})))");
    }

    private static void EmitMathfClamp01(MethodCompiler mc)
    {
        var a = mc.Pop();
        string v = mc.NewTemp("float");
        mc.Emit($"{v} = static_cast<float>({a.Expr});");
        mc.Push(StackKind.R8, "float", $"(({v} < 0.0f) ? 0.0f : (({v} > 1.0f) ? 1.0f : {v}))");
    }

    private static void EmitMathfSign(MethodCompiler mc)
    {
        var a = mc.Pop();
        string v = mc.NewTemp("float");
        mc.Emit($"{v} = static_cast<float>({a.Expr});");
        // Matches Unity's `f >= 0f ? 1f : -1f` (including +0/-0 -> 1f and NaN -> -1f).
        mc.Push(StackKind.R8, "float", $"(({v} >= 0.0f) ? 1.0f : -1.0f)");
    }

    private static void EmitMathfMinMax(MethodCompiler mc, bool isFloat, bool isMax)
    {
        var b = mc.Pop();
        var a = mc.Pop();
        string ct = isFloat ? "float" : "int32_t";
        StackKind kind = isFloat ? StackKind.R8 : StackKind.I4;
        string va = mc.NewTemp(ct);
        string vb = mc.NewTemp(ct);
        mc.Emit($"{va} = static_cast<{ct}>({a.Expr});");
        mc.Emit($"{vb} = static_cast<{ct}>({b.Expr});");
        string op = isMax ? ">" : "<";
        mc.Push(kind, ct, $"(({va} {op} {vb}) ? {va} : {vb})");
    }

    private static void EmitMathfClamp(MethodCompiler mc, bool isFloat)
    {
        var hi = mc.Pop();
        var lo = mc.Pop();
        var val = mc.Pop();
        string ct = isFloat ? "float" : "int32_t";
        StackKind kind = isFloat ? StackKind.R8 : StackKind.I4;
        string vv = mc.NewTemp(ct);
        string vlo = mc.NewTemp(ct);
        string vhi = mc.NewTemp(ct);
        mc.Emit($"{vv} = static_cast<{ct}>({val.Expr});");
        mc.Emit($"{vlo} = static_cast<{ct}>({lo.Expr});");
        mc.Emit($"{vhi} = static_cast<{ct}>({hi.Expr});");
        // Matches Unity's `if (v < lo) v = lo; else if (v > hi) v = hi; return v;`
        // (never throws when lo > hi; passes NaN through unchanged).
        mc.Push(kind, ct, $"(({vv} < {vlo}) ? {vlo} : (({vv} > {vhi}) ? {vhi} : {vv}))");
    }

    private static void EmitMathfLerp(MethodCompiler mc, bool clamped)
    {
        var t = mc.Pop();
        var b = mc.Pop();
        var a = mc.Pop();
        string va = mc.NewTemp("float");
        string vb = mc.NewTemp("float");
        string vt = mc.NewTemp("float");
        mc.Emit($"{va} = static_cast<float>({a.Expr});");
        mc.Emit($"{vb} = static_cast<float>({b.Expr});");
        mc.Emit($"{vt} = static_cast<float>({t.Expr});");
        if (clamped)
            mc.Emit($"{vt} = (({vt} < 0.0f) ? 0.0f : (({vt} > 1.0f) ? 1.0f : {vt}));");
        if (mc.Comp.MonoFloatSemantics)
        {
            mc.Push(StackKind.R8, "float",
                $"static_cast<float>(static_cast<double>({va}) + ((static_cast<double>({vb}) - static_cast<double>({va})) * static_cast<double>({vt})))");
        }
        else
        {
            mc.Push(StackKind.R8, "float", $"({va} + (({vb} - {va}) * {vt}))");
        }
    }

    private static void EmitMathfInverseLerp(MethodCompiler mc)
    {
        var val = mc.Pop();
        var b = mc.Pop();
        var a = mc.Pop();
        string va = mc.NewTemp("float");
        string vb = mc.NewTemp("float");
        string vv = mc.NewTemp("float");
        string vr = mc.NewTemp("float");
        string vq = mc.NewTemp("float");
        mc.Emit($"{va} = static_cast<float>({a.Expr});");
        mc.Emit($"{vb} = static_cast<float>({b.Expr});");
        mc.Emit($"{vv} = static_cast<float>({val.Expr});");
        mc.Emit($"{vr} = 0.0f;");
        string qExpr = mc.Comp.MonoFloatSemantics
            ? $"static_cast<float>((static_cast<double>({vv}) - static_cast<double>({va})) / (static_cast<double>({vb}) - static_cast<double>({va})))"
            : $"(({vv} - {va}) / ({vb} - {va}))";
        mc.Emit($"if ({va} != {vb}) {{ {vq} = {qExpr}; {vr} = (({vq} < 0.0f) ? 0.0f : (({vq} > 1.0f) ? 1.0f : {vq})); }}");
        mc.Push(StackKind.R8, "float", vr);
    }

    // Selecting a lowering emits nothing: dn2cpp also asks it for the methods a delegate, an address or reflection
    // binds, and replays the lowering as that method's own body.
    public Action<MethodCompiler>? ResolveCall(MethodInfo callee, bool isCallvirt)
    {
        if (IsBinaryFormatterSerialize(callee) || IsBinaryFormatterDeserialize(callee))
            return mc => EmitBinaryFormatterCall(mc, callee, isCallvirt);
        if (TryResolveUnityMathf(callee) is { } mathf)
            return mathf;
        if (!IsRadicalInternalCall(callee.DeclaringClass, callee))
            return null;
        return mc => EmitIcall(mc, callee);
    }

    private void EmitIcall(MethodCompiler mc, MethodInfo callee)
    {
        var sig = callee.Signature;
        int argc = sig.ParameterTypes.Length;
        var popped = new StackEntry[argc];
        for (int i = argc - 1; i >= 0; i--)
            popped[i] = mc.Pop();

        StackEntry? recv = callee.IsStatic ? null : mc.Pop();

        string icallName = IcallFullName(callee);
        EmittedIcalls.TryAdd(icallName, 0);
        string retCpp = IcallCppParamType(sig.ReturnType);
        bool hasRet = !sig.ReturnType.IsVoid;

        var fnParams = new List<string>();
        var callArgs = new List<string>();

        if (!callee.IsStatic && recv is not null)
        {
            string declCpp = CppTypes.Of(TypeDesc.MakeClass(callee.DeclaringClass));
            string thisCpp = callee.DeclaringClass.IsValueType ? (declCpp + "*") : declCpp;
            fnParams.Add(thisCpp);
            callArgs.Add($"reinterpret_cast<{thisCpp}>({recv.Expr})");
        }

        for (int i = 0; i < argc; i++)
        {
            string pCpp = IcallCppParamType(sig.ParameterTypes[i]);
            fnParams.Add(pCpp);
            callArgs.Add(MarshalArgExpr(popped[i], sig.ParameterTypes[i], pCpp));
        }

        string fnType = $"{retCpp}(*)({string.Join(", ", fnParams)})";
        string escapedName = EscapeCppString(icallName);
        string slotName = IcallSlotName(icallName);

        // Emit shared per-icall BSS slot load (relaxed on Vita/ARM, acquire elsewhere) + cold
        // out-of-line slow path. See RADICAL_DN2CPP_ICALL_SLOT_LOAD_ORDER in dn2cpp_radical.h.
        string callStmt = $"reinterpret_cast<{fnType}>(_rad_p)({string.Join(", ", callArgs)})";
        if (!hasRet)
        {
            mc.Emit(
                $"{{ extern RADICAL_DN2CPP_ICALL_SLOT_VIS std::atomic<void*> {slotName}; " +
                $"void* _rad_p = {slotName}.load(RADICAL_DN2CPP_ICALL_SLOT_LOAD_ORDER); " +
                $"if (RADICAL_DN2CPP_UNLIKELY(!_rad_p)) _rad_p = dn2cpp_radical_resolve_icall_slot(&{slotName}, {escapedName}); " +
                $"{callStmt}; }}");
        }
        else
        {
            string dnCpp = CppTypes.Of(sig.ReturnType);
            string retExpr = sig.ReturnType.Kind == TypeKind.Primitive && sig.ReturnType.Primitive == PrimitiveTypeCode.Boolean
                ? $"static_cast<int32_t>({callStmt} ? 1 : 0)"
                : (dnCpp == retCpp ? callStmt
                    : (dnCpp.EndsWith("*", StringComparison.Ordinal) ? $"reinterpret_cast<{dnCpp}>({callStmt})" : $"static_cast<{dnCpp}>({callStmt})"));
            string lambda =
                $"([&]() -> {dnCpp} {{ extern RADICAL_DN2CPP_ICALL_SLOT_VIS std::atomic<void*> {slotName}; " +
                $"void* _rad_p = {slotName}.load(RADICAL_DN2CPP_ICALL_SLOT_LOAD_ORDER); " +
                $"if (RADICAL_DN2CPP_UNLIKELY(!_rad_p)) _rad_p = dn2cpp_radical_resolve_icall_slot(&{slotName}, {escapedName}); " +
                $"return {retExpr}; }}())";
            mc.Push(CppTypes.KindOf(sig.ReturnType), dnCpp, lambda);
        }
    }

    public bool TryEmitNewobj(MethodCompiler mc, MethodInfo ctor) => false;

    internal static string EscapeCppString(string s)
    {
        var sb = new StringBuilder(s.Length + 2);
        sb.Append('"');
        foreach (char c in s)
        {
            if (c == '\\') sb.Append("\\\\");
            else if (c == '"') sb.Append("\\\"");
            else if (c == '\n') sb.Append("\\n");
            else if (c == '\r') sb.Append("\\r");
            else if (c == '\t') sb.Append("\\t");
            else sb.Append(c);
        }
        sb.Append('"');
        return sb.ToString();
    }
}

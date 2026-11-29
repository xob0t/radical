using System;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;
using Repairs;

// Repairs to the game's SteamManager, in the T2D port's rule style (docs/repairs.md there): a rule names the
// method, keys each marker by its kind and the part of its text that is Rewind's (a helper, a P/Invoke shape),
// pins the hashes of the IL around it, and puts back only the call the marker stands for. Values come from the
// marker's own text in the user's Rewind output, never from this file. The port takes every Steamworks call out
// of the game (Steam is offline on the Vita), so it never repaired these; Radical runs Steam on PC.
// Read against the native code with tools/recovered/disasm.py.
static partial class Rules
{
    // SteamManager.Awake(): three P/Invokes of Steamworks.NET's wrappers, inlined, whose targets Rewind lost
    // (`__call_indirect(__pinvoke(), ...)`), and two inlined typeofs.
    //
    // - The two `__address(... InternalBoxEnum(typeof(T) ...) + 32L)` markers, each behind the IL's own test of
    //   T's RuntimeTypeHandle and followed by GetType(): Type.GetTypeFromHandle of the token the test loads.
    // - The marker whose second argument is CSteamAPIContext.GetSteamApps(): the P/Invoke
    //   NativeMethods.ISteamApps_BIsSubscribedApp(interface, AppId_t), the app id the marker's third argument.
    // - The other P/Invoke marker: NativeMethods.SteamAPI_RestartAppIfNecessary(AppId_t), the app id its second
    //   argument; the arguments after it are registers the call doesn't read.
    //
    // Each bool result goes into Rewind's int64 local, which the IL then narrows with conv.u1.
    static void SteamManagerAwake(Engine e)
    {
        MethodRepair m = e.Method("com.twissgreen.unity.SteamManager::Awake()", "8a37ff9b");
        foreach (Site s in m.Sites("__address(__reference_arithmetic((Enum.InternalBoxEnum(typeof(", 2, "ce80fbbb 356baa57"))
        {
            TypeReference token = TokenBefore(s);
            s.Replace(0, 1, il => il.Emit(Instruction.Create(OpCodes.Ldtoken, token)).Call("System.Type::GetTypeFromHandle(RuntimeTypeHandle)"));
        }
        MethodReference appId = ExternalMethod(e, "Steamworks", "Steamworks.AppId_t", ".ctor", 1);
        MethodReference subscribedApp = ExternalMethod(e, "Steamworks", "Steamworks.NativeMethods", "ISteamApps_BIsSubscribedApp", 2);
        MethodReference getApps = ExternalMethod(e, "Steamworks", "Steamworks.CSteamAPIContext", "GetSteamApps", 0);
        MethodReference restart = ExternalMethod(e, "Steamworks", "Steamworks.NativeMethods", "SteamAPI_RestartAppIfNecessary", 1);
        Site subscribed = m.Site("__call_indirect(__pinvoke(), CSteamAPIContext.GetSteamApps(),", "ace5afbc");
        int subscribedId = checked((int)subscribed.Marker.IntArg(2));
        subscribed.With(il => il.Emit(Instruction.Create(OpCodes.Call, getApps)).I4(subscribedId).Emit(Instruction.Create(OpCodes.Newobj, appId))
                                .Emit(Instruction.Create(OpCodes.Call, subscribedApp)).Op(OpCodes.Conv_U8));
        Site restartSite = m.Site("__call_indirect(__pinvoke(),", "e8e61442");
        int restartId = checked((int)restartSite.Marker.IntArg(1));
        restartSite.With(il => il.I4(restartId).Emit(Instruction.Create(OpCodes.Newobj, appId)).Emit(Instruction.Create(OpCodes.Call, restart)).Op(OpCodes.Conv_U8));
    }

    // SteamManager.OnEnable(): the P/Invoke marker that marshals a delegate (GetFunctionPointerForDelegateInternal)
    // after InteropHelp.TestIfAvailableClient() and CSteamAPIContext.GetSteamClient(): the P/Invoke
    // NativeMethods.ISteamClient_SetWarningMessageHook(interface, hook), the interface in V6 and the delegate in
    // V5 (the marker's t#s). The P/Invoke marshals the delegate itself. The method's inlined delegate
    // constructions are the delegate pattern's (tools/recovered/repairs/Delegates.cs), so the rule is partial.
    static void SteamManagerOnEnable(Engine e)
    {
        MethodRepair m = e.Method("com.twissgreen.unity.SteamManager::OnEnable()", "646e4886");
        MethodReference hook = ExternalMethod(e, "Steamworks", "Steamworks.NativeMethods", "ISteamClient_SetWarningMessageHook", 2);
        m.Site("__call_indirect(__pinvoke(), t#, Marshal.GetFunctionPointerForDelegateInternal(t#))", "b1638093")
         .With(il => il.Ldloc(6).Ldloc(5).Emit(Instruction.Create(OpCodes.Call, hook)));
        m.Partial();
    }

    // The type token the IL loads (ldtoken) shortly before a typeof marker; its name must be the marker's.
    static TypeReference TokenBefore(Site s)
    {
        Instruction p = s.First.Previous;
        for (int i = 0; p != null && i < 12; i++, p = p.Previous)
            if (p.OpCode.Code == Code.Ldtoken && p.Operand is TypeReference)
            {
                var t = (TypeReference)p.Operand;
                if (!s.Marker.Text.Contains("typeof(" + t.Name + ")")) break;
                return t;
            }
        throw new RepairException("no ldtoken of the marker's type before \"" + s.Marker.Text + "\"");
    }

    // A type of another assembly (Steamworks), which the game's module may not reference yet.
    static TypeReference External(Engine e, string assembly, string type)
    {
        AssemblyDefinition a = e.Module.AssemblyResolver.Resolve(new AssemblyNameReference(assembly, null));
        TypeDefinition t = a == null ? null : a.MainModule.GetType(type);
        if (t == null) throw new RepairException("no type " + type + " in " + assembly);
        return e.Module.ImportReference(t);
    }

    static MethodReference ExternalMethod(Engine e, string assembly, string type, string name, int parameters)
    {
        TypeDefinition t = External(e, assembly, type).Resolve();
        var hits = t.Methods.Where(x => x.Name == name && x.Parameters.Count == parameters).ToList();
        if (hits.Count != 1) throw new RepairException(hits.Count + " methods " + type + "::" + name + " with " + parameters + " parameters");
        return e.Module.ImportReference(hits[0]);
    }
}

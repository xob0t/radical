using System;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;
using Repairs;

// Repairs to the game's SteamManager (Steamworks.NET's sample manager, as the game ships it), in the T2D port's
// rule style. The port takes every Steamworks call out of the game (Steam is offline on the Vita), so it never
// repaired these; Radical runs Steam as shipped on PC. Written from the native code of the Steam release
// (build 24040403), read with tools/recovered/disasm.py.
static partial class Rules
{
    // SteamManager.Awake(): three calls Steamworks.NET's wrappers make, inlined into Awake, each a P/Invoke
    // whose target Rewind lost (`__call_indirect(__pinvoke(), ...)`), and Packsize.Test()'s two typeofs.
    //
    // - `Marshal.SizeOf(typeof(Packsize.ValvePackingSentinel_t))` and `(typeof(RemoteStorageEnumerateUserSub-
    //   scribedFilesResult_t))`: the Type object of the RuntimeTypeHandle the IL already loads (ldtoken); Rewind
    //   reads it as the object at the handle plus 32 and calls GetType() on that. The value is
    //   Type.GetTypeFromHandle of the same token.
    // - `SteamAPI.RestartAppIfNecessary((AppId_t)1718460)`: NativeMethods.SteamAPI_RestartAppIfNecessary(appId);
    //   Rewind's other arguments (t22 to t24) are registers the call doesn't read.
    // - `SteamApps.BIsSubscribedApp((AppId_t)1718460)`, after InteropHelp.TestIfAvailableClient():
    //   NativeMethods.ISteamApps_BIsSubscribedApp(CSteamAPIContext.GetSteamApps(), appId).
    //
    // Each bool result goes into Rewind's int64 local, which the IL then narrows with conv.u1.
    static void SteamManagerAwake(Engine e)
    {
        MethodRepair m = e.Method("com.twissgreen.unity.SteamManager::Awake()", "8a37ff9b");
        TypeReference sentinel = External(e, "Steamworks", "Steamworks.Packsize/ValvePackingSentinel_t");
        TypeReference subscribed = External(e, "Steamworks", "Steamworks.RemoteStorageEnumerateUserSubscribedFilesResult_t");
        m.Site("__address(__reference_arithmetic((Enum.InternalBoxEnum(typeof(ValvePackingSentinel_t)", "ce80fbbb")
         .Replace(0, 1, il => il.Emit(Instruction.Create(OpCodes.Ldtoken, sentinel)).Call("System.Type::GetTypeFromHandle(RuntimeTypeHandle)"));
        m.Site("__address(__reference_arithmetic((Enum.InternalBoxEnum(typeof(RemoteStorageEnumerateUserSubscribedFilesResult_t)", "356baa57")
         .Replace(0, 1, il => il.Emit(Instruction.Create(OpCodes.Ldtoken, subscribed)).Call("System.Type::GetTypeFromHandle(RuntimeTypeHandle)"));
        MethodReference appId = ExternalMethod(e, "Steamworks", "Steamworks.AppId_t", ".ctor", 1);
        MethodReference subscribedApp = ExternalMethod(e, "Steamworks", "Steamworks.NativeMethods", "ISteamApps_BIsSubscribedApp", 2);
        MethodReference getApps = ExternalMethod(e, "Steamworks", "Steamworks.CSteamAPIContext", "GetSteamApps", 0);
        MethodReference restart = ExternalMethod(e, "Steamworks", "Steamworks.NativeMethods", "SteamAPI_RestartAppIfNecessary", 1);
        m.Site("__call_indirect(__pinvoke(), CSteamAPIContext.GetSteamApps(), 1718460L)", "ace5afbc")
         .With(il => il.Emit(Instruction.Create(OpCodes.Call, getApps)).I4(1718460).Emit(Instruction.Create(OpCodes.Newobj, appId))
                       .Emit(Instruction.Create(OpCodes.Call, subscribedApp)).Op(OpCodes.Conv_U8));
        m.Site("__call_indirect(__pinvoke(), 1718460L,", "e8e61442")
         .With(il => il.I4(1718460).Emit(Instruction.Create(OpCodes.Newobj, appId)).Emit(Instruction.Create(OpCodes.Call, restart)).Op(OpCodes.Conv_U8));
    }

    // SteamManager.OnEnable(): `SteamClient.SetWarningMessageHook(m_SteamAPIWarningMessageHook)` inlined after
    // InteropHelp.TestIfAvailableClient(): NativeMethods.ISteamClient_SetWarningMessageHook(GetSteamClient(), hook),
    // the client in V6 and the hook in V5; Rewind lost the P/Invoke and kept the delegate's marshaling
    // (GetFunctionPointerForDelegateInternal), which the P/Invoke's own marshaling does. The three inlined
    // delegate constructions are left to the delegate pattern (tools/recovered/repairs/Delegates.cs), so the rule
    // is partial.
    static void SteamManagerOnEnable(Engine e)
    {
        MethodRepair m = e.Method("com.twissgreen.unity.SteamManager::OnEnable()", "646e4886");
        MethodReference hook = ExternalMethod(e, "Steamworks", "Steamworks.NativeMethods", "ISteamClient_SetWarningMessageHook", 2);
        m.Site("__call_indirect(__pinvoke(), t#, Marshal.GetFunctionPointerForDelegateInternal(t#))", "b1638093")
         .With(il => il.Ldloc(6).Ldloc(5).Emit(Instruction.Create(OpCodes.Call, hook)));
        m.Partial();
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

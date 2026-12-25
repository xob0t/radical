// Clean-room parameterized FMOD Studio redirection pass for FMODUnity.dll (C# 5 + Mono.Cecil 0.10.0-beta6).
//
// Supports BOTH FMOD bringup modes:
//   1. Direct `fmodstudio` P/Invoke redirection (Mono mode, RewriteWrappers = false):
//      Redirects all active `fmodstudio` P/Invokes (FMOD 2.01 & 2.03 Studio + Core FFT DSP) to
//      `Radical.Fmod.FmodNative` (configurable via FmodRedirectOptions) and stubs inactive P/Invokes.
//   2. Active `FMOD.*` / `FMOD.Studio.*` C# wrapper rewriting (IL2CPP/Rewind mode, RewriteWrappers = true):
//      Replaces active FMOD managed wrapper bodies directly with calls into `Radical.Fmod.FmodNative`,
//      bypassing Rewind P/Invoke marshaling gaps, stubs any remaining gapped inactive FMOD wrappers,
//      strips all `fmodstudio` P/Invokes and `ModuleReference`s, and verifies zero remain.
//
// Self-contained: requires only Mono.Cecil and standard BCL (no port-specific helper dependencies).
// Copyright (c) 2026 xob0t (MIT License).

using System;
using System.Collections.Generic;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;

public sealed class FmodRedirectOptions
{
    public string ShimAssembly = "FmodCompat";
    public string ShimNamespace = "Radical.Fmod";
    public string ShimType = "FmodNative";
    public bool RewriteWrappers = false;
    public bool StubGappedWrappers = true;
    public int ExpectedRedirected = -1;
    public int ExpectedStubbed = -1;
}

public static class FmodRedirectWrappers
{
    public static int Run(ModuleDefinition module, List<string> log, List<string> errors)
    {
        var opts = new FmodRedirectOptions
        {
            ShimAssembly = FmodRedirect.DefaultOptions.ShimAssembly,
            ShimNamespace = FmodRedirect.DefaultOptions.ShimNamespace,
            ShimType = FmodRedirect.DefaultOptions.ShimType,
            RewriteWrappers = true,
            StubGappedWrappers = true,
        };
        return FmodRedirect.Run(module, log, errors, opts);
    }
}

public static class FmodRedirect
{
    public static readonly FmodRedirectOptions DefaultOptions = new FmodRedirectOptions();

    // Active FMOD Studio (2.01 + 2.03) and Core FFT DSP P/Invoke entry points implemented in FmodNative.
    static readonly HashSet<string> ActiveEntryPoints = new HashSet<string>(StringComparer.Ordinal)
    {
        "FMOD_Studio_ParseID",
        "FMOD_Studio_System_Create",
        "FMOD_Studio_System_IsValid",
        "FMOD_Studio_System_SetAdvancedSettings",
        "FMOD_Studio_System_Initialize",
        "FMOD_Studio_System_Release",
        "FMOD_Studio_System_Update",
        "FMOD_Studio_System_FlushCommands",
        "FMOD_Studio_System_FlushSampleLoading",
        "FMOD_Studio_System_GetCoreSystem",
        "FMOD_Studio_System_GetEvent",
        "FMOD_Studio_System_GetBus",
        "FMOD_Studio_System_GetVCA",
        "FMOD_Studio_System_GetBank",
        "FMOD_Studio_System_GetEventByID",
        "FMOD_Studio_System_GetBusByID",
        "FMOD_Studio_System_GetVCAByID",
        "FMOD_Studio_System_LookupID",
        "FMOD_Studio_System_LookupPath",
        "FMOD_Studio_System_GetParameterDescriptionByName",
        "FMOD_Studio_System_GetParameterDescriptionByID",
        "FMOD_Studio_System_GetParameterDescriptionCount",
        "FMOD_Studio_System_SetParameterByName",
        "FMOD_Studio_System_SetParameterByID",
        "FMOD_Studio_System_SetParameterByNameWithLabel",
        "FMOD_Studio_System_SetParameterByIDWithLabel",
        "FMOD_Studio_System_GetParameterByName",
        "FMOD_Studio_System_GetParameterByID",
        "FMOD_Studio_System_GetNumListeners",
        "FMOD_Studio_System_SetNumListeners",
        "FMOD_Studio_System_SetListenerAttributes",
        "FMOD_Studio_System_GetListenerAttributes",
        "FMOD_Studio_System_LoadBankFile",
        "FMOD_Studio_System_LoadBankMemory",
        "FMOD_Studio_System_UnloadAll",
        "FMOD_Studio_System_GetBankCount",
        "FMOD_Studio_System_GetBankList",

        "FMOD_Studio_EventDescription_IsValid",
        "FMOD_Studio_EventDescription_GetID",
        "FMOD_Studio_EventDescription_GetPath",
        "FMOD_Studio_EventDescription_GetParameterDescriptionCount",
        "FMOD_Studio_EventDescription_GetParameterDescriptionByIndex",
        "FMOD_Studio_EventDescription_GetParameterDescriptionByName",
        "FMOD_Studio_EventDescription_GetParameterDescriptionByID",
        "FMOD_Studio_EventDescription_GetParameterLabelByIndex",
        "FMOD_Studio_EventDescription_GetParameterLabelByName",
        "FMOD_Studio_EventDescription_GetParameterLabelByID",
        "FMOD_Studio_EventDescription_GetLength",
        "FMOD_Studio_EventDescription_GetMinimumDistance",
        "FMOD_Studio_EventDescription_GetMaximumDistance",
        "FMOD_Studio_EventDescription_GetMinMaxDistance",
        "FMOD_Studio_EventDescription_GetSoundSize",
        "FMOD_Studio_EventDescription_IsSnapshot",
        "FMOD_Studio_EventDescription_IsOneshot",
        "FMOD_Studio_EventDescription_IsStream",
        "FMOD_Studio_EventDescription_Is3D",
        "FMOD_Studio_EventDescription_IsDopplerEnabled",
        "FMOD_Studio_EventDescription_HasCue",
        "FMOD_Studio_EventDescription_HasSustainPoint",
        "FMOD_Studio_EventDescription_CreateInstance",
        "FMOD_Studio_EventDescription_GetInstanceCount",
        "FMOD_Studio_EventDescription_GetInstanceList",
        "FMOD_Studio_EventDescription_LoadSampleData",
        "FMOD_Studio_EventDescription_UnloadSampleData",
        "FMOD_Studio_EventDescription_GetSampleLoadingState",
        "FMOD_Studio_EventDescription_ReleaseAllInstances",
        "FMOD_Studio_EventDescription_SetCallback",
        "FMOD_Studio_EventDescription_GetUserData",
        "FMOD_Studio_EventDescription_SetUserData",

        "FMOD_Studio_EventInstance_IsValid",
        "FMOD_Studio_EventInstance_GetDescription",
        "FMOD_Studio_EventInstance_GetSystem",
        "FMOD_Studio_EventInstance_GetVolume",
        "FMOD_Studio_EventInstance_SetVolume",
        "FMOD_Studio_EventInstance_GetPitch",
        "FMOD_Studio_EventInstance_SetPitch",
        "FMOD_Studio_EventInstance_Get3DAttributes",
        "FMOD_Studio_EventInstance_Set3DAttributes",
        "FMOD_Studio_EventInstance_GetProperty",
        "FMOD_Studio_EventInstance_SetProperty",
        "FMOD_Studio_EventInstance_GetPaused",
        "FMOD_Studio_EventInstance_SetPaused",
        "FMOD_Studio_EventInstance_Start",
        "FMOD_Studio_EventInstance_Stop",
        "FMOD_Studio_EventInstance_GetTimelinePosition",
        "FMOD_Studio_EventInstance_SetTimelinePosition",
        "FMOD_Studio_EventInstance_GetPlaybackState",
        "FMOD_Studio_EventInstance_GetMinMaxDistance",
        "FMOD_Studio_EventInstance_Release",
        "FMOD_Studio_EventInstance_IsVirtual",
        "FMOD_Studio_EventInstance_GetParameterByName",
        "FMOD_Studio_EventInstance_SetParameterByName",
        "FMOD_Studio_EventInstance_SetParameterByNameWithLabel",
        "FMOD_Studio_EventInstance_GetParameterByID",
        "FMOD_Studio_EventInstance_SetParameterByID",
        "FMOD_Studio_EventInstance_SetParameterByIDWithLabel",
        "FMOD_Studio_EventInstance_TriggerCue",
        "FMOD_Studio_EventInstance_KeyOff",
        "FMOD_Studio_EventInstance_SetCallback",
        "FMOD_Studio_EventInstance_GetUserData",
        "FMOD_Studio_EventInstance_SetUserData",

        "FMOD_Studio_Bus_IsValid",
        "FMOD_Studio_Bus_GetID",
        "FMOD_Studio_Bus_GetPath",
        "FMOD_Studio_Bus_GetVolume",
        "FMOD_Studio_Bus_SetVolume",
        "FMOD_Studio_Bus_GetPaused",
        "FMOD_Studio_Bus_SetPaused",
        "FMOD_Studio_Bus_GetMute",
        "FMOD_Studio_Bus_SetMute",
        "FMOD_Studio_Bus_StopAllEvents",
        "FMOD_Studio_Bus_LockChannelGroup",
        "FMOD_Studio_Bus_UnlockChannelGroup",
        "FMOD_Studio_Bus_GetChannelGroup",

        "FMOD_Studio_VCA_IsValid",
        "FMOD_Studio_VCA_GetID",
        "FMOD_Studio_VCA_GetPath",
        "FMOD_Studio_VCA_GetVolume",
        "FMOD_Studio_VCA_SetVolume",

        "FMOD_Studio_Bank_IsValid",
        "FMOD_Studio_Bank_GetID",
        "FMOD_Studio_Bank_GetPath",
        "FMOD_Studio_Bank_Unload",
        "FMOD_Studio_Bank_LoadSampleData",
        "FMOD_Studio_Bank_UnloadSampleData",
        "FMOD_Studio_Bank_GetLoadingState",
        "FMOD_Studio_Bank_GetSampleLoadingState",
        "FMOD_Studio_Bank_GetEventCount",
        "FMOD_Studio_Bank_GetEventList",
        "FMOD_Studio_Bank_GetStringCount",

        "FMOD5_System_GetMasterChannelGroup",
        "FMOD5_System_GetChannelsPlaying",
        "FMOD5_System_CreateDSPByType",
        "FMOD5_ChannelGroup_AddDSP",
        "FMOD5_ChannelGroup_RemoveDSP",
        "FMOD5_ChannelGroup_GetDSPIndex",
        "FMOD5_ChannelGroup_GetDSP",
        "FMOD5_ChannelGroup_GetNumDSPs",
        "FMOD5_DSP_SetParameterInt",
        "FMOD5_DSP_GetParameterInt",
        "FMOD5_DSP_GetParameterData",
        "FMOD5_DSP_Release",
    };

    public static int Run(ModuleDefinition module, List<string> log, List<string> errors)
    {
        return Run(module, log, errors, DefaultOptions);
    }

    public static int Run(ModuleDefinition module, List<string> log, List<string> errors, FmodRedirectOptions options)
    {
        if (options == null) options = DefaultOptions;
        TypeReference shimType = FindOrMakeType(module, options.ShimNamespace, options.ShimType, options.ShimAssembly);
        var unsupportedRef = new MethodReference("Unsupported", module.TypeSystem.Void, shimType) { HasThis = false };
        unsupportedRef.Parameters.Add(new ParameterDefinition(module.TypeSystem.String));

        var ctx = new WrapperContext { Module = module, ShimType = shimType, Options = options };
        int wrappersRewritten = 0;
        int gappedWrappersStubbed = 0;
        if (options.RewriteWrappers)
        {
            wrappersRewritten = RewriteManagedWrappers(ctx, log, errors);
            if (options.StubGappedWrappers)
                gappedWrappersStubbed = StubRemainingGappedWrappers(module, unsupportedRef, log);
        }

        int redirected = 0;
        int stubbed = 0;
        foreach (TypeDefinition type in AllTypes(module.Types).ToList())
        {
            foreach (MethodDefinition method in type.Methods.ToList())
            {
                if (!method.HasPInvokeInfo || method.PInvokeInfo.Module == null) continue;
                string modName = method.PInvokeInfo.Module.Name;
                if (!modName.StartsWith("fmodstudio", StringComparison.OrdinalIgnoreCase)) continue;

                string entryPoint = string.IsNullOrEmpty(method.PInvokeInfo.EntryPoint)
                    ? method.Name
                    : method.PInvokeInfo.EntryPoint;

                method.PInvokeInfo = null;
                method.Attributes &= ~MethodAttributes.PInvokeImpl;
                method.ImplAttributes = MethodImplAttributes.IL | MethodImplAttributes.Managed;
                method.Body = new MethodBody(method) { InitLocals = true };

                if (ActiveEntryPoints.Contains(entryPoint))
                {
                    EmitPInvokeRedirect(ctx, method, entryPoint);
                    redirected++;
                }
                else
                {
                    EmitStub(module, method, unsupportedRef, entryPoint);
                    stubbed++;
                }
            }
        }

        // Remove all fmodstudio module references.
        foreach (ModuleReference mr in module.ModuleReferences.ToList())
        {
            if (mr.Name.StartsWith("fmodstudio", StringComparison.OrdinalIgnoreCase))
                module.ModuleReferences.Remove(mr);
        }

        // Verify zero fmodstudio P/Invokes remain.
        foreach (TypeDefinition type in AllTypes(module.Types))
            foreach (MethodDefinition m in type.Methods)
                if (m.HasPInvokeInfo && m.PInvokeInfo.Module != null &&
                    m.PInvokeInfo.Module.Name.StartsWith("fmodstudio", StringComparison.OrdinalIgnoreCase))
                    errors.Add("FmodRedirect: P/Invoke remains on " + m.FullName);

        log.Add("FMOD redirected " + redirected + " active P/Invokes to " + options.ShimNamespace + "." + options.ShimType +
                ", stubbed " + stubbed + " inactive P/Invokes" +
                (options.RewriteWrappers
                    ? ", rewrote " + wrappersRewritten + " active C# wrappers, stubbed " + gappedWrappersStubbed + " gapped inactive wrappers"
                    : ""));

        if (options.ExpectedRedirected >= 0 && redirected != options.ExpectedRedirected)
            errors.Add("FmodRedirect: expected " + options.ExpectedRedirected + " redirected P/Invokes, got " + redirected);
        if (options.ExpectedStubbed >= 0 && stubbed != options.ExpectedStubbed)
            errors.Add("FmodRedirect: expected " + options.ExpectedStubbed + " stubbed P/Invokes, got " + stubbed);

        return redirected + stubbed + wrappersRewritten + gappedWrappersStubbed;
    }

    // ------------------------------------------------------------ Wrapper Mode (IL2CPP / Rewind)

    sealed class WrapperContext
    {
        public ModuleDefinition Module;
        public TypeReference ShimType;
        public FmodRedirectOptions Options;
        public MethodReference CallbackAdapterCtor;
        public MethodReference CallbackAdapterInvoke;
        public TypeReference FmodEventCallbackType;
        public MethodReference FmodEventCallbackCtor;
    }

    static int RewriteManagedWrappers(WrapperContext ctx, List<string> log, List<string> errors)
    {
        ModuleDefinition module = ctx.Module;
        int count = 0;

        foreach (TypeDefinition type in AllTypes(module.Types).ToList())
        {
            string full = type.FullName;
            if (full != "FMOD.Studio.Util" &&
                full != "FMOD.Studio.System" &&
                full != "FMOD.Studio.EventDescription" &&
                full != "FMOD.Studio.EventInstance" &&
                full != "FMOD.Studio.Bus" &&
                full != "FMOD.Studio.VCA" &&
                full != "FMOD.Studio.Bank" &&
                full != "FMOD.System" &&
                full != "FMOD.ChannelGroup" &&
                full != "FMOD.DSP")
                continue;

            FieldDefinition handleField = type.Fields.FirstOrDefault(f => !f.IsStatic && f.Name == "handle");
            foreach (MethodDefinition method in type.Methods.ToList())
            {
                if (method.HasPInvokeInfo || method.IsConstructor) continue;
                if (TryRewriteWrapper(ctx, type, handleField, method, errors))
                    count++;
            }
        }
        return count;
    }

    static bool TryRewriteWrapper(
        WrapperContext ctx, TypeDefinition type, FieldDefinition handleField, MethodDefinition m, List<string> errors)
    {
        string t = type.FullName;
        string n = m.Name;
        int pc = m.Parameters.Count;
        ModuleDefinition mod = ctx.Module;

        // FMOD.Studio.Util
        if (t == "FMOD.Studio.Util" && n == "parseID" && pc == 2 && m.IsStatic)
            return EmitDirectWrapper(ctx, m, null, "M_ParseID");

        if (handleField == null && !(t == "FMOD.Studio.System" && n == "create" && m.IsStatic))
            return false;

        // FMOD.Studio.System
        if (t == "FMOD.Studio.System")
        {
            if (n == "create" && pc == 1 && m.IsStatic)
                return EmitSystemCreate(ctx, m);
            if (n == "isValid" && pc == 0)
                return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_System_IsValid");
            if (n == "setAdvancedSettings" && pc == 1)
                return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_System_SetAdvancedSettings");
            if (n == "setAdvancedSettings" && pc == 2)
                return EmitDirectWrapper(ctx, m, handleField, "M_System_SetAdvancedSettings");
            if (n == "initialize" && pc == 4)
                return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_System_Initialize");
            if (n == "release" && pc == 0)
                return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_System_Release");
            if (n == "update" && pc == 0)
                return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_System_Update");
            if (n == "flushCommands" && pc == 0)
                return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_System_FlushCommands");
            if (n == "flushSampleLoading" && pc == 0)
                return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_System_FlushSampleLoading");
            if (n == "getCoreSystem" && pc == 1)
                return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_System_GetCoreSystem");
            if (n == "getEvent" && pc == 2)
                return EmitDirectWrapper(ctx, m, handleField, "M_System_GetEvent");
            if (n == "getBus" && pc == 2)
                return EmitDirectWrapper(ctx, m, handleField, "M_System_GetBus");
            if (n == "getVCA" && pc == 2)
                return EmitDirectWrapper(ctx, m, handleField, "M_System_GetVCA");
            if (n == "getBank" && pc == 2)
                return EmitDirectWrapper(ctx, m, handleField, "M_System_GetBank");
            if (n == "getEventByID" && pc == 2)
                return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_System_GetEventByID");
            if (n == "getBusByID" && pc == 2)
                return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_System_GetBusByID");
            if (n == "getVCAByID" && pc == 2)
                return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_System_GetVCAByID");
            if (n == "lookupID" && pc == 2)
                return EmitDirectWrapper(ctx, m, handleField, "M_System_LookupID");
            if (n == "lookupPath" && pc == 2)
                return EmitDirectWrapper(ctx, m, handleField, "M_System_LookupPath");
            if (n == "getParameterDescriptionByName" && pc == 2)
                return EmitDirectWrapper(ctx, m, handleField, "M_System_GetParameterDescriptionByName");
            if (n == "getParameterDescriptionByID" && pc == 2)
                return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_System_GetParameterDescriptionByID");
            if (n == "getParameterDescriptionCount" && pc == 1)
                return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_System_GetParameterDescriptionCount");
            if (n == "setParameterByName" && pc == 3)
                return EmitDirectWrapper(ctx, m, handleField, "M_System_SetParameterByName");
            if (n == "setParameterByID" && pc == 3)
                return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_System_SetParameterByID");
            if (n == "setParameterByNameWithLabel" && pc == 3)
                return EmitDirectWrapper(ctx, m, handleField, "M_System_SetParameterByNameWithLabel");
            if (n == "setParameterByIDWithLabel" && pc == 3)
                return EmitDirectWrapper(ctx, m, handleField, "M_System_SetParameterByIDWithLabel");
            if (n == "setParametersByIDs" && pc == 4)
                return EmitSetParametersByIDs(ctx, m, handleField, "FMOD_Studio_System_SetParameterByID");
            if (n == "getParameterByName" && pc == 2)
                return EmitDirectWrapper(ctx, m, handleField, "M_System_GetParameterByName", extraOutFloat: true);
            if (n == "getParameterByName" && pc == 3)
                return EmitDirectWrapper(ctx, m, handleField, "M_System_GetParameterByName");
            if (n == "getParameterByID" && pc == 2)
                return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_System_GetParameterByID", extraOutFloat: true);
            if (n == "getParameterByID" && pc == 3)
                return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_System_GetParameterByID");
            if (n == "getNumListeners" && pc == 1)
                return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_System_GetNumListeners");
            if (n == "setNumListeners" && pc == 1)
                return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_System_SetNumListeners");
            if (n == "setListenerAttributes" && pc == 2)
                return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_System_SetListenerAttributes", extraZeroIntPtr: true);
            if (n == "setListenerAttributes" && pc == 3)
                return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_System_SetListenerAttributes");
            if (n == "getListenerAttributes" && pc == 2)
                return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_System_GetListenerAttributes", extraZeroIntPtr: true);
            if (n == "getListenerAttributes" && pc == 3)
                return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_System_GetListenerAttributes");
            if (n == "loadBankFile" && pc == 3)
                return EmitDirectWrapper(ctx, m, handleField, "M_System_LoadBankFile");
            if (n == "unloadAll" && pc == 0)
                return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_System_UnloadAll");
            if (n == "getBankCount" && pc == 1)
                return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_System_GetBankCount");
            if (n == "getBankList" && pc == 1)
                return EmitHandleListWrapper(ctx, m, handleField, "FMOD_Studio_System_GetBankCount", "FMOD_Studio_System_GetBankList");
            return false;
        }

        // FMOD.Studio.EventDescription
        if (t == "FMOD.Studio.EventDescription")
        {
            if (n == "isValid" && pc == 0) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventDescription_IsValid");
            if (n == "getID" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventDescription_GetID");
            if (n == "getPath" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "M_EventDescription_GetPath");
            if (n == "getParameterDescriptionCount" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventDescription_GetParameterDescriptionCount");
            if (n == "getParameterDescriptionByIndex" && pc == 2) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventDescription_GetParameterDescriptionByIndex");
            if (n == "getParameterDescriptionByName" && pc == 2) return EmitDirectWrapper(ctx, m, handleField, "M_EventDescription_GetParameterDescriptionByName");
            if (n == "getParameterDescriptionByID" && pc == 2) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventDescription_GetParameterDescriptionByID");
            if (n == "getParameterLabelByIndex" && pc == 3) return EmitDirectWrapper(ctx, m, handleField, "M_EventDescription_GetParameterLabelByIndex");
            if (n == "getParameterLabelByName" && pc == 3) return EmitDirectWrapper(ctx, m, handleField, "M_EventDescription_GetParameterLabelByName");
            if (n == "getParameterLabelByID" && pc == 3) return EmitDirectWrapper(ctx, m, handleField, "M_EventDescription_GetParameterLabelByID");
            if (n == "getLength" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventDescription_GetLength");
            if (n == "getMinimumDistance" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventDescription_GetMinimumDistance");
            if (n == "getMaximumDistance" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventDescription_GetMaximumDistance");
            if (n == "getMinMaxDistance" && pc == 2) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventDescription_GetMinMaxDistance");
            if (n == "getSoundSize" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventDescription_GetSoundSize");
            if (n == "isSnapshot" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventDescription_IsSnapshot");
            if (n == "isOneshot" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventDescription_IsOneshot");
            if (n == "isStream" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventDescription_IsStream");
            if (n == "is3D" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventDescription_Is3D");
            if (n == "isDopplerEnabled" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventDescription_IsDopplerEnabled");
            if (n == "hasCue" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventDescription_HasCue");
            if (n == "hasSustainPoint" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventDescription_HasSustainPoint");
            if (n == "createInstance" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventDescription_CreateInstance");
            if (n == "getInstanceCount" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventDescription_GetInstanceCount");
            if (n == "getInstanceList" && pc == 1) return EmitHandleListWrapper(ctx, m, handleField, "FMOD_Studio_EventDescription_GetInstanceCount", "FMOD_Studio_EventDescription_GetInstanceList");
            if (n == "loadSampleData" && pc == 0) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventDescription_LoadSampleData");
            if (n == "unloadSampleData" && pc == 0) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventDescription_UnloadSampleData");
            if (n == "getSampleLoadingState" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventDescription_GetSampleLoadingState");
            if (n == "releaseAllInstances" && pc == 0) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventDescription_ReleaseAllInstances");
            if (n == "setCallback" && pc == 2) return EmitSetCallbackWrapper(ctx, m, handleField, "M_EventDescription_SetCallback");
            if (n == "getUserData" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventDescription_GetUserData");
            if (n == "setUserData" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventDescription_SetUserData");
            return false;
        }

        // FMOD.Studio.EventInstance
        if (t == "FMOD.Studio.EventInstance")
        {
            if (n == "isValid" && pc == 0) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventInstance_IsValid");
            if (n == "getDescription" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventInstance_GetDescription");
            if (n == "getSystem" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventInstance_GetSystem");
            if (n == "getVolume" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventInstance_GetVolume", extraOutFloat: true);
            if (n == "getVolume" && pc == 2) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventInstance_GetVolume");
            if (n == "setVolume" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventInstance_SetVolume");
            if (n == "getPitch" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventInstance_GetPitch", extraOutFloat: true);
            if (n == "getPitch" && pc == 2) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventInstance_GetPitch");
            if (n == "setPitch" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventInstance_SetPitch");
            if (n == "get3DAttributes" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventInstance_Get3DAttributes");
            if (n == "set3DAttributes" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventInstance_Set3DAttributes");
            if (n == "getProperty" && pc == 2) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventInstance_GetProperty");
            if (n == "setProperty" && pc == 2) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventInstance_SetProperty");
            if (n == "getPaused" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventInstance_GetPaused");
            if (n == "setPaused" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventInstance_SetPaused");
            if (n == "start" && pc == 0) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventInstance_Start");
            if (n == "stop" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventInstance_Stop");
            if (n == "getTimelinePosition" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventInstance_GetTimelinePosition");
            if (n == "setTimelinePosition" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventInstance_SetTimelinePosition");
            if (n == "getPlaybackState" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventInstance_GetPlaybackState");
            if (n == "getMinMaxDistance" && pc == 2) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventInstance_GetMinMaxDistance");
            if (n == "release" && pc == 0) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventInstance_Release");
            if (n == "isVirtual" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventInstance_IsVirtual");
            if (n == "getParameterByName" && pc == 2) return EmitDirectWrapper(ctx, m, handleField, "M_EventInstance_GetParameterByName", extraOutFloat: true);
            if (n == "getParameterByName" && pc == 3) return EmitDirectWrapper(ctx, m, handleField, "M_EventInstance_GetParameterByName");
            if (n == "setParameterByName" && pc == 3) return EmitDirectWrapper(ctx, m, handleField, "M_EventInstance_SetParameterByName");
            if (n == "setParameterByNameWithLabel" && pc == 3) return EmitDirectWrapper(ctx, m, handleField, "M_EventInstance_SetParameterByNameWithLabel");
            if (n == "getParameterByID" && pc == 2) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventInstance_GetParameterByID", extraOutFloat: true);
            if (n == "getParameterByID" && pc == 3) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventInstance_GetParameterByID");
            if (n == "setParameterByID" && pc == 3) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventInstance_SetParameterByID");
            if (n == "setParameterByIDWithLabel" && pc == 3) return EmitDirectWrapper(ctx, m, handleField, "M_EventInstance_SetParameterByIDWithLabel");
            if (n == "setParametersByIDs" && pc == 4) return EmitSetParametersByIDs(ctx, m, handleField, "FMOD_Studio_EventInstance_SetParameterByID");
            if (n == "triggerCue" && pc == 0) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventInstance_TriggerCue");
            if (n == "keyOff" && pc == 0) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventInstance_KeyOff");
            if (n == "setCallback" && pc == 2) return EmitSetCallbackWrapper(ctx, m, handleField, "M_EventInstance_SetCallback");
            if (n == "getUserData" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventInstance_GetUserData");
            if (n == "setUserData" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_EventInstance_SetUserData");
            return false;
        }

        // FMOD.Studio.Bus
        if (t == "FMOD.Studio.Bus")
        {
            if (n == "isValid" && pc == 0) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_Bus_IsValid");
            if (n == "getID" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_Bus_GetID");
            if (n == "getPath" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "M_Bus_GetPath");
            if (n == "getVolume" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_Bus_GetVolume", extraOutFloat: true);
            if (n == "getVolume" && pc == 2) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_Bus_GetVolume");
            if (n == "setVolume" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_Bus_SetVolume");
            if (n == "getPaused" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_Bus_GetPaused");
            if (n == "setPaused" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_Bus_SetPaused");
            if (n == "getMute" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_Bus_GetMute");
            if (n == "setMute" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_Bus_SetMute");
            if (n == "stopAllEvents" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_Bus_StopAllEvents");
            if (n == "lockChannelGroup" && pc == 0) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_Bus_LockChannelGroup");
            if (n == "unlockChannelGroup" && pc == 0) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_Bus_UnlockChannelGroup");
            if (n == "getChannelGroup" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_Bus_GetChannelGroup");
            return false;
        }

        // FMOD.Studio.VCA
        if (t == "FMOD.Studio.VCA")
        {
            if (n == "isValid" && pc == 0) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_VCA_IsValid");
            if (n == "getID" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_VCA_GetID");
            if (n == "getPath" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "M_VCA_GetPath");
            if (n == "getVolume" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_VCA_GetVolume", extraOutFloat: true);
            if (n == "getVolume" && pc == 2) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_VCA_GetVolume");
            if (n == "setVolume" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_VCA_SetVolume");
            return false;
        }

        // FMOD.Studio.Bank
        if (t == "FMOD.Studio.Bank")
        {
            if (n == "isValid" && pc == 0) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_Bank_IsValid");
            if (n == "getID" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_Bank_GetID");
            if (n == "getPath" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "M_Bank_GetPath");
            if (n == "unload" && pc == 0) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_Bank_Unload");
            if (n == "loadSampleData" && pc == 0) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_Bank_LoadSampleData");
            if (n == "unloadSampleData" && pc == 0) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_Bank_UnloadSampleData");
            if (n == "getLoadingState" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_Bank_GetLoadingState");
            if (n == "getSampleLoadingState" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_Bank_GetSampleLoadingState");
            if (n == "getEventCount" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_Bank_GetEventCount");
            if (n == "getEventList" && pc == 1) return EmitHandleListWrapper(ctx, m, handleField, "FMOD_Studio_Bank_GetEventCount", "FMOD_Studio_Bank_GetEventList");
            if (n == "getStringCount" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD_Studio_Bank_GetStringCount");
            return false;
        }

        // FMOD.System (Core)
        if (t == "FMOD.System")
        {
            if (n == "getMasterChannelGroup" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD5_System_GetMasterChannelGroup");
            if (n == "createDSPByType" && pc == 2) return EmitDirectWrapper(ctx, m, handleField, "FMOD5_System_CreateDSPByType");
            if (n == "getChannelsPlaying" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD5_System_GetChannelsPlaying", extraOutInt: true);
            if (n == "getChannelsPlaying" && pc == 2) return EmitDirectWrapper(ctx, m, handleField, "FMOD5_System_GetChannelsPlaying");
            if (n == "release" && pc == 0) return EmitReturnZero(m);
            if (n == "update" && pc == 0) return EmitReturnZero(m);
            if (n == "mixerSuspend" && pc == 0) return EmitReturnZero(m);
            if (n == "mixerResume" && pc == 0) return EmitReturnZero(m);
            return false;
        }

        // FMOD.ChannelGroup (Core)
        if (t == "FMOD.ChannelGroup")
        {
            if (n == "addDSP" && pc == 2) return EmitDirectWrapper(ctx, m, handleField, "FMOD5_ChannelGroup_AddDSP");
            if (n == "removeDSP" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD5_ChannelGroup_RemoveDSP");
            if (n == "getDSPIndex" && pc == 2) return EmitDirectWrapper(ctx, m, handleField, "FMOD5_ChannelGroup_GetDSPIndex");
            if (n == "getDSP" && pc == 2) return EmitDirectWrapper(ctx, m, handleField, "FMOD5_ChannelGroup_GetDSP");
            if (n == "getNumDSPs" && pc == 1) return EmitDirectWrapper(ctx, m, handleField, "FMOD5_ChannelGroup_GetNumDSPs");
            return false;
        }

        // FMOD.DSP (Core)
        if (t == "FMOD.DSP")
        {
            if (n == "setParameterInt" && pc == 2) return EmitDirectWrapper(ctx, m, handleField, "FMOD5_DSP_SetParameterInt");
            if (n == "getParameterInt" && pc == 2) return EmitDspGetParamInt(ctx, m, handleField);
            if (n == "getParameterData" && pc == 3) return EmitDirectWrapper(ctx, m, handleField, "M_DSP_GetParameterData");
            if (n == "release" && pc == 0) return EmitDirectWrapper(ctx, m, handleField, "FMOD5_DSP_Release");
            return false;
        }

        // Suppress unused-variable warning in C# 5.
        if (mod == null && errors != null) return false;
        return false;
    }

    static bool EmitReturnZero(MethodDefinition method)
    {
        method.Body = new MethodBody(method) { InitLocals = true };
        ILProcessor il = method.Body.GetILProcessor();
        if (method.ReturnType.MetadataType != MetadataType.Void) il.Emit(OpCodes.Ldc_I4_0);
        il.Emit(OpCodes.Ret);
        return true;
    }

    static FieldDefinition TryGetHandleField(TypeReference tr)
    {
        try
        {
            TypeDefinition td = tr.Resolve();
            if (td == null || !td.IsValueType || td.IsEnum || td.IsPrimitive) return null;
            if (td.Fields.Count(f => !f.IsStatic) != 1) return null;
            FieldDefinition f0 = td.Fields.First(f => !f.IsStatic);
            return (f0.Name == "handle" && f0.FieldType.FullName == "System.IntPtr") ? f0 : null;
        }
        catch
        {
            return null;
        }
    }

    static bool EmitSystemCreate(WrapperContext ctx, MethodDefinition method)
    {
        ModuleDefinition mod = ctx.Module;
        TypeReference sysElem = ((ByReferenceType)method.Parameters[0].ParameterType).ElementType;
        FieldDefinition hField = TryGetHandleField(sysElem);
        if (hField == null) return false;

        method.Body = new MethodBody(method) { InitLocals = true };
        ILProcessor il = method.Body.GetILProcessor();
        var target = new MethodReference("FMOD_Studio_System_Create", MapReturnType(mod, method.ReturnType), ctx.ShimType) { HasThis = false };
        target.Parameters.Add(new ParameterDefinition(new ByReferenceType(mod.TypeSystem.IntPtr)));
        target.Parameters.Add(new ParameterDefinition(mod.TypeSystem.UInt32));

        il.Emit(OpCodes.Ldarg_0);
        il.Emit(OpCodes.Ldflda, hField);
        il.Emit(OpCodes.Ldc_I4_0);
        il.Emit(OpCodes.Call, target);
        il.Emit(OpCodes.Ret);
        return true;
    }

    static bool EmitDspGetParamInt(WrapperContext ctx, MethodDefinition method, FieldDefinition handleField)
    {
        ModuleDefinition mod = ctx.Module;
        method.Body = new MethodBody(method) { InitLocals = true };
        ILProcessor il = method.Body.GetILProcessor();
        var target = new MethodReference("FMOD5_DSP_GetParameterInt", MapReturnType(mod, method.ReturnType), ctx.ShimType) { HasThis = false };
        target.Parameters.Add(new ParameterDefinition(mod.TypeSystem.IntPtr));
        target.Parameters.Add(new ParameterDefinition(mod.TypeSystem.Int32));
        target.Parameters.Add(new ParameterDefinition(new ByReferenceType(mod.TypeSystem.Int32)));
        target.Parameters.Add(new ParameterDefinition(mod.TypeSystem.IntPtr));
        target.Parameters.Add(new ParameterDefinition(mod.TypeSystem.Int32));

        il.Emit(OpCodes.Ldarg_0);
        il.Emit(OpCodes.Ldfld, handleField);
        il.Emit(OpCodes.Ldarg_1);
        il.Emit(OpCodes.Ldarg_2);
        il.Emit(OpCodes.Ldc_I4_0);
        il.Emit(OpCodes.Conv_I);
        il.Emit(OpCodes.Ldc_I4_0);
        il.Emit(OpCodes.Call, target);
        il.Emit(OpCodes.Ret);
        return true;
    }

    static bool EmitDirectWrapper(
        WrapperContext ctx, MethodDefinition method, FieldDefinition thisHandleField, string targetName,
        bool extraOutFloat = false, bool extraOutInt = false, bool extraZeroIntPtr = false)
    {
        ModuleDefinition mod = ctx.Module;
        method.Body = new MethodBody(method) { InitLocals = true };
        ILProcessor il = method.Body.GetILProcessor();
        var target = new MethodReference(targetName, MapReturnType(mod, method.ReturnType), ctx.ShimType) { HasThis = false };

        if (thisHandleField != null)
        {
            target.Parameters.Add(new ParameterDefinition(mod.TypeSystem.IntPtr));
            il.Emit(OpCodes.Ldarg_0);
            il.Emit(OpCodes.Ldfld, thisHandleField);
        }

        foreach (ParameterDefinition p in method.Parameters)
        {
            TypeReference pt = p.ParameterType;
            if (pt.IsByReference)
            {
                TypeReference elem = ((ByReferenceType)pt).ElementType;
                FieldDefinition elemHandle = TryGetHandleField(elem);
                if (elemHandle != null)
                {
                    target.Parameters.Add(new ParameterDefinition(new ByReferenceType(mod.TypeSystem.IntPtr)));
                    il.Emit(OpCodes.Ldarg, p);
                    il.Emit(OpCodes.Ldflda, elemHandle);
                }
                else if (elem.IsPrimitive || elem.FullName == "System.IntPtr" || elem.FullName == "System.String")
                {
                    target.Parameters.Add(new ParameterDefinition(pt));
                    il.Emit(OpCodes.Ldarg, p);
                }
                else
                {
                    target.Parameters.Add(new ParameterDefinition(mod.TypeSystem.IntPtr));
                    il.Emit(OpCodes.Ldarg, p);
                    il.Emit(OpCodes.Conv_U);
                }
            }
            else if (IsEnum(pt))
            {
                target.Parameters.Add(new ParameterDefinition(EnumUnderlyingType(mod, pt)));
                il.Emit(OpCodes.Ldarg, p);
            }
            else if (pt.IsValueType && !pt.IsPrimitive && pt.FullName != "System.IntPtr")
            {
                FieldDefinition paramHandle = TryGetHandleField(pt);
                if (paramHandle != null)
                {
                    target.Parameters.Add(new ParameterDefinition(mod.TypeSystem.IntPtr));
                    il.Emit(OpCodes.Ldarga, p);
                    il.Emit(OpCodes.Ldfld, paramHandle);
                }
                else
                {
                    target.Parameters.Add(new ParameterDefinition(mod.TypeSystem.IntPtr));
                    il.Emit(OpCodes.Ldarga, p);
                    il.Emit(OpCodes.Conv_U);
                }
            }
            else
            {
                target.Parameters.Add(new ParameterDefinition(pt));
                il.Emit(OpCodes.Ldarg, p);
            }
        }

        if (extraOutFloat)
        {
            var dummy = new VariableDefinition(mod.TypeSystem.Single);
            method.Body.Variables.Add(dummy);
            target.Parameters.Add(new ParameterDefinition(new ByReferenceType(mod.TypeSystem.Single)));
            il.Emit(OpCodes.Ldloca, dummy);
        }
        if (extraOutInt)
        {
            var dummy = new VariableDefinition(mod.TypeSystem.Int32);
            method.Body.Variables.Add(dummy);
            target.Parameters.Add(new ParameterDefinition(new ByReferenceType(mod.TypeSystem.Int32)));
            il.Emit(OpCodes.Ldloca, dummy);
        }
        if (extraZeroIntPtr)
        {
            target.Parameters.Add(new ParameterDefinition(mod.TypeSystem.IntPtr));
            il.Emit(OpCodes.Ldc_I4_0);
            il.Emit(OpCodes.Conv_I);
        }

        il.Emit(OpCodes.Call, target);
        il.Emit(OpCodes.Ret);
        return true;
    }

    static bool EmitSetParametersByIDs(WrapperContext ctx, MethodDefinition method, FieldDefinition handleField, string singleTargetName)
    {
        // Loop 0..min(count, ids.Length, values.Length) calling FMOD_Studio_*_SetParameterByID(this.handle, &ids[i], values[i], ignoreseekspeed).
        ModuleDefinition mod = ctx.Module;
        var idsArrType = method.Parameters[0].ParameterType as ArrayType;
        if (idsArrType == null) return false;
        TypeReference idElemType = idsArrType.ElementType;

        method.Body = new MethodBody(method) { InitLocals = true };
        var vCount = new VariableDefinition(mod.TypeSystem.Int32);
        var vIdx = new VariableDefinition(mod.TypeSystem.Int32);
        method.Body.Variables.Add(vCount);
        method.Body.Variables.Add(vIdx);

        var setOne = new MethodReference(singleTargetName, mod.TypeSystem.Int32, ctx.ShimType) { HasThis = false };
        setOne.Parameters.Add(new ParameterDefinition(mod.TypeSystem.IntPtr));
        setOne.Parameters.Add(new ParameterDefinition(mod.TypeSystem.IntPtr));
        setOne.Parameters.Add(new ParameterDefinition(mod.TypeSystem.Single));
        setOne.Parameters.Add(new ParameterDefinition(mod.TypeSystem.Boolean));

        ILProcessor il = method.Body.GetILProcessor();
        Instruction retOk = il.Create(OpCodes.Ldc_I4_0);
        Instruction checkIdsLen = il.Create(OpCodes.Ldarg_1);
        Instruction checkValsLen = il.Create(OpCodes.Ldarg_2);
        Instruction startLoop = il.Create(OpCodes.Ldc_I4_0);
        Instruction loopBody = il.Create(OpCodes.Ldarg_0);
        Instruction loopCond = il.Create(OpCodes.Ldloc, vIdx);

        // if (ids == null || values == null || count <= 0) return OK;
        il.Emit(OpCodes.Ldarg_1);
        il.Emit(OpCodes.Brfalse, retOk);
        il.Emit(OpCodes.Ldarg_2);
        il.Emit(OpCodes.Brfalse, retOk);
        il.Emit(OpCodes.Ldarg_3);
        il.Emit(OpCodes.Stloc, vCount);
        il.Emit(OpCodes.Ldloc, vCount);
        il.Emit(OpCodes.Ldc_I4_0);
        il.Emit(OpCodes.Ble, retOk);

        // if (ids.Length < vCount) vCount = ids.Length;
        il.Append(checkIdsLen);
        il.Emit(OpCodes.Ldlen);
        il.Emit(OpCodes.Conv_I4);
        il.Emit(OpCodes.Ldloc, vCount);
        il.Emit(OpCodes.Bge, checkValsLen);
        il.Emit(OpCodes.Ldarg_1);
        il.Emit(OpCodes.Ldlen);
        il.Emit(OpCodes.Conv_I4);
        il.Emit(OpCodes.Stloc, vCount);

        // if (values.Length < vCount) vCount = values.Length;
        il.Append(checkValsLen);
        il.Emit(OpCodes.Ldlen);
        il.Emit(OpCodes.Conv_I4);
        il.Emit(OpCodes.Ldloc, vCount);
        il.Emit(OpCodes.Bge, startLoop);
        il.Emit(OpCodes.Ldarg_2);
        il.Emit(OpCodes.Ldlen);
        il.Emit(OpCodes.Conv_I4);
        il.Emit(OpCodes.Stloc, vCount);

        il.Append(startLoop);
        il.Emit(OpCodes.Stloc, vIdx);
        il.Emit(OpCodes.Br, loopCond);

        il.Append(loopBody);
        il.Emit(OpCodes.Ldfld, handleField);
        il.Emit(OpCodes.Ldarg_1);
        il.Emit(OpCodes.Ldloc, vIdx);
        il.Emit(OpCodes.Ldelema, idElemType);
        il.Emit(OpCodes.Conv_U);
        il.Emit(OpCodes.Ldarg_2);
        il.Emit(OpCodes.Ldloc, vIdx);
        il.Emit(OpCodes.Ldelem_R4);
        il.Emit(OpCodes.Ldarg, method.Parameters[3]);
        il.Emit(OpCodes.Call, setOne);
        il.Emit(OpCodes.Pop);

        il.Emit(OpCodes.Ldloc, vIdx);
        il.Emit(OpCodes.Ldc_I4_1);
        il.Emit(OpCodes.Add);
        il.Emit(OpCodes.Stloc, vIdx);

        il.Append(loopCond);
        il.Emit(OpCodes.Ldloc, vCount);
        il.Emit(OpCodes.Blt, loopBody);

        il.Append(retOk);
        il.Emit(OpCodes.Ret);
        return true;
    }

    static bool EmitHandleListWrapper(
        WrapperContext ctx, MethodDefinition method, FieldDefinition handleField, string countName, string listName)
    {
        ModuleDefinition mod = ctx.Module;
        var outRef = method.Parameters[0].ParameterType as ByReferenceType;
        var arrType = outRef != null ? outRef.ElementType as ArrayType : null;
        if (arrType == null) return false;
        TypeReference elemType = arrType.ElementType;
        FieldDefinition elemHandle = TryGetHandleField(elemType);
        if (elemHandle == null) return false;

        method.Body = new MethodBody(method) { InitLocals = true };
        var vRc = new VariableDefinition(mod.TypeSystem.Int32);
        var vCount = new VariableDefinition(mod.TypeSystem.Int32);
        var vActual = new VariableDefinition(mod.TypeSystem.Int32);
        var vRaw = new VariableDefinition(new ArrayType(mod.TypeSystem.IntPtr));
        var vRes = new VariableDefinition(arrType);
        var vIdx = new VariableDefinition(mod.TypeSystem.Int32);
        method.Body.Variables.Add(vRc);
        method.Body.Variables.Add(vCount);
        method.Body.Variables.Add(vActual);
        method.Body.Variables.Add(vRaw);
        method.Body.Variables.Add(vRes);
        method.Body.Variables.Add(vIdx);

        var getCount = new MethodReference(countName, mod.TypeSystem.Int32, ctx.ShimType) { HasThis = false };
        getCount.Parameters.Add(new ParameterDefinition(mod.TypeSystem.IntPtr));
        getCount.Parameters.Add(new ParameterDefinition(new ByReferenceType(mod.TypeSystem.Int32)));

        var getList = new MethodReference(listName, mod.TypeSystem.Int32, ctx.ShimType) { HasThis = false };
        getList.Parameters.Add(new ParameterDefinition(mod.TypeSystem.IntPtr));
        getList.Parameters.Add(new ParameterDefinition(new ArrayType(mod.TypeSystem.IntPtr)));
        getList.Parameters.Add(new ParameterDefinition(mod.TypeSystem.Int32));
        getList.Parameters.Add(new ParameterDefinition(new ByReferenceType(mod.TypeSystem.Int32)));

        ILProcessor il = method.Body.GetILProcessor();
        Instruction emptyOut = il.Create(OpCodes.Ldarg_1);
        Instruction loopBody = il.Create(OpCodes.Ldloc, vRes);
        Instruction loopCond = il.Create(OpCodes.Ldloc, vIdx);

        il.Emit(OpCodes.Ldarg_0);
        il.Emit(OpCodes.Ldfld, handleField);
        il.Emit(OpCodes.Ldloca, vCount);
        il.Emit(OpCodes.Call, getCount);
        il.Emit(OpCodes.Stloc, vRc);
        il.Emit(OpCodes.Ldloc, vRc);
        il.Emit(OpCodes.Brtrue, emptyOut);
        il.Emit(OpCodes.Ldloc, vCount);
        il.Emit(OpCodes.Ldc_I4_0);
        il.Emit(OpCodes.Ble, emptyOut);

        il.Emit(OpCodes.Ldloc, vCount);
        il.Emit(OpCodes.Newarr, mod.TypeSystem.IntPtr);
        il.Emit(OpCodes.Stloc, vRaw);

        il.Emit(OpCodes.Ldarg_0);
        il.Emit(OpCodes.Ldfld, handleField);
        il.Emit(OpCodes.Ldloc, vRaw);
        il.Emit(OpCodes.Ldloc, vCount);
        il.Emit(OpCodes.Ldloca, vActual);
        il.Emit(OpCodes.Call, getList);
        il.Emit(OpCodes.Stloc, vRc);
        il.Emit(OpCodes.Ldloc, vRc);
        il.Emit(OpCodes.Brtrue, emptyOut);
        il.Emit(OpCodes.Ldloc, vActual);
        il.Emit(OpCodes.Ldc_I4_0);
        il.Emit(OpCodes.Ble, emptyOut);

        il.Emit(OpCodes.Ldloc, vActual);
        il.Emit(OpCodes.Newarr, elemType);
        il.Emit(OpCodes.Stloc, vRes);

        il.Emit(OpCodes.Ldc_I4_0);
        il.Emit(OpCodes.Stloc, vIdx);
        il.Emit(OpCodes.Br, loopCond);

        il.Append(loopBody);
        il.Emit(OpCodes.Ldloc, vIdx);
        il.Emit(OpCodes.Ldelema, elemType);
        il.Emit(OpCodes.Ldloc, vRaw);
        il.Emit(OpCodes.Ldloc, vIdx);
        il.Emit(OpCodes.Ldelem_I);
        il.Emit(OpCodes.Stfld, elemHandle);
        il.Emit(OpCodes.Ldloc, vIdx);
        il.Emit(OpCodes.Ldc_I4_1);
        il.Emit(OpCodes.Add);
        il.Emit(OpCodes.Stloc, vIdx);

        il.Append(loopCond);
        il.Emit(OpCodes.Ldloc, vActual);
        il.Emit(OpCodes.Blt, loopBody);

        il.Emit(OpCodes.Ldarg_1);
        il.Emit(OpCodes.Ldloc, vRes);
        il.Emit(OpCodes.Stind_Ref);
        il.Emit(OpCodes.Ldloc, vRc);
        il.Emit(OpCodes.Ret);

        il.Append(emptyOut);
        il.Emit(OpCodes.Ldc_I4_0);
        il.Emit(OpCodes.Newarr, elemType);
        il.Emit(OpCodes.Stind_Ref);
        il.Emit(OpCodes.Ldloc, vRc);
        il.Emit(OpCodes.Ret);
        return true;
    }

    static bool EnsureCallbackAdapter(WrapperContext ctx, TypeReference eventCallbackType)
    {
        if (ctx.CallbackAdapterCtor != null) return true;
        ModuleDefinition mod = ctx.Module;
        TypeDefinition cbDef = eventCallbackType.Resolve();
        if (cbDef == null) return false;
        MethodDefinition invokeDef = cbDef.Methods.FirstOrDefault(x => x.Name == "Invoke" && x.Parameters.Count == 3);
        if (invokeDef == null || invokeDef.Parameters[1].ParameterType.FullName != "System.IntPtr") return false;

        TypeReference objType = mod.TypeSystem.Object;
        var objCtor = new MethodReference(".ctor", mod.TypeSystem.Void, objType) { HasThis = true };

        // Synthesize zero-reflection adapter class inside FMODUnity.dll:
        // sealed class __RadicalFmodCallbackAdapter {
        //     readonly EVENT_CALLBACK _cb;
        //     public __RadicalFmodCallbackAdapter(EVENT_CALLBACK cb) { _cb = cb; }
        //     public int Invoke(uint type, IntPtr inst, IntPtr param) { return (int)_cb((EVENT_CALLBACK_TYPE)type, inst, param); }
        // }
        var adapter = new TypeDefinition(
            "FMOD.Studio",
            "__RadicalFmodCallbackAdapter",
            TypeAttributes.NotPublic | TypeAttributes.Sealed | TypeAttributes.BeforeFieldInit,
            objType);
        var cbField = new FieldDefinition("_cb", FieldAttributes.Private | FieldAttributes.InitOnly, eventCallbackType);
        adapter.Fields.Add(cbField);

        var ctor = new MethodDefinition(
            ".ctor",
            MethodAttributes.Public | MethodAttributes.HideBySig | MethodAttributes.SpecialName | MethodAttributes.RTSpecialName,
            mod.TypeSystem.Void);
        ctor.Parameters.Add(new ParameterDefinition("cb", ParameterAttributes.None, eventCallbackType));
        ILProcessor cil = ctor.Body.GetILProcessor();
        cil.Emit(OpCodes.Ldarg_0);
        cil.Emit(OpCodes.Call, objCtor);
        cil.Emit(OpCodes.Ldarg_0);
        cil.Emit(OpCodes.Ldarg_1);
        cil.Emit(OpCodes.Stfld, cbField);
        cil.Emit(OpCodes.Ret);
        adapter.Methods.Add(ctor);

        var invoke = new MethodDefinition(
            "Invoke",
            MethodAttributes.Public | MethodAttributes.HideBySig,
            mod.TypeSystem.Int32);
        invoke.Parameters.Add(new ParameterDefinition("type", ParameterAttributes.None, mod.TypeSystem.UInt32));
        invoke.Parameters.Add(new ParameterDefinition("inst", ParameterAttributes.None, mod.TypeSystem.IntPtr));
        invoke.Parameters.Add(new ParameterDefinition("param", ParameterAttributes.None, mod.TypeSystem.IntPtr));
        ILProcessor iil = invoke.Body.GetILProcessor();
        iil.Emit(OpCodes.Ldarg_0);
        iil.Emit(OpCodes.Ldfld, cbField);
        iil.Emit(OpCodes.Ldarg_1);
        iil.Emit(OpCodes.Ldarg_2);
        iil.Emit(OpCodes.Ldarg_3);
        iil.Emit(OpCodes.Callvirt, invokeDef);
        iil.Emit(OpCodes.Ret);
        adapter.Methods.Add(invoke);

        mod.Types.Add(adapter);

        TypeReference delegateType = FindOrMakeType(mod, ctx.Options.ShimNamespace, "FmodEventCallback", ctx.Options.ShimAssembly);
        var delegateCtor = new MethodReference(".ctor", mod.TypeSystem.Void, delegateType) { HasThis = true };
        delegateCtor.Parameters.Add(new ParameterDefinition(mod.TypeSystem.Object));
        delegateCtor.Parameters.Add(new ParameterDefinition(mod.TypeSystem.IntPtr));

        ctx.CallbackAdapterCtor = ctor;
        ctx.CallbackAdapterInvoke = invoke;
        ctx.FmodEventCallbackType = delegateType;
        ctx.FmodEventCallbackCtor = delegateCtor;
        return true;
    }

    static bool EmitSetCallbackWrapper(WrapperContext ctx, MethodDefinition method, FieldDefinition handleField, string targetName)
    {
        ModuleDefinition mod = ctx.Module;
        TypeReference cbType = method.Parameters[0].ParameterType;
        if (!EnsureCallbackAdapter(ctx, cbType)) return false;

        method.Body = new MethodBody(method) { InitLocals = true };
        var vWrapped = new VariableDefinition(ctx.FmodEventCallbackType);
        method.Body.Variables.Add(vWrapped);

        var target = new MethodReference(targetName, MapReturnType(mod, method.ReturnType), ctx.ShimType) { HasThis = false };
        target.Parameters.Add(new ParameterDefinition(mod.TypeSystem.IntPtr));
        target.Parameters.Add(new ParameterDefinition(ctx.FmodEventCallbackType));
        target.Parameters.Add(new ParameterDefinition(mod.TypeSystem.UInt32));

        ILProcessor il = method.Body.GetILProcessor();
        Instruction doCall = il.Create(OpCodes.Ldarg_0);

        il.Emit(OpCodes.Ldarg_1);
        il.Emit(OpCodes.Brfalse, doCall);
        il.Emit(OpCodes.Ldarg_1);
        il.Emit(OpCodes.Newobj, ctx.CallbackAdapterCtor);
        il.Emit(OpCodes.Ldftn, ctx.CallbackAdapterInvoke);
        il.Emit(OpCodes.Newobj, ctx.FmodEventCallbackCtor);
        il.Emit(OpCodes.Stloc, vWrapped);

        il.Append(doCall);
        il.Emit(OpCodes.Ldfld, handleField);
        il.Emit(OpCodes.Ldloc, vWrapped);
        il.Emit(OpCodes.Ldarg_2);
        il.Emit(OpCodes.Call, target);
        il.Emit(OpCodes.Ret);
        return true;
    }

    static bool HasRewindMarker(MethodDefinition method)
    {
        if (!method.HasBody) return false;
        foreach (Instruction ins in method.Body.Instructions)
        {
            if (ins.OpCode != OpCodes.Call) continue;
            var mr = ins.Operand as MethodReference;
            if (mr != null && mr.DeclaringType != null &&
                mr.DeclaringType.FullName == "__Rewind" &&
                (mr.Name == "Opaque" || mr.Name == "Effect"))
                return true;
        }
        return false;
    }

    static int StubRemainingGappedWrappers(ModuleDefinition module, MethodReference unsupportedRef, List<string> log)
    {
        int stubbed = 0;
        foreach (TypeDefinition type in AllTypes(module.Types))
        {
            if (!type.FullName.StartsWith("FMOD.", StringComparison.Ordinal)) continue;
            foreach (MethodDefinition method in type.Methods)
            {
                if (method.HasPInvokeInfo || method.IsConstructor || !HasRewindMarker(method)) continue;
                method.Body = new MethodBody(method) { InitLocals = true };
                EmitStub(module, method, unsupportedRef, type.FullName + "::" + method.Name);
                stubbed++;
            }
        }
        return stubbed;
    }

    // ------------------------------------------------------------ P/Invoke Mode (Mono) & Shared Helpers

    static void EmitPInvokeRedirect(WrapperContext ctx, MethodDefinition method, string entryPoint)
    {
        ModuleDefinition module = ctx.Module;
        TypeReference shimType = ctx.ShimType;

        if ((entryPoint == "FMOD_Studio_EventDescription_SetCallback" ||
             entryPoint == "FMOD_Studio_EventInstance_SetCallback") &&
            method.Parameters.Count == 3 &&
            method.Parameters[1].ParameterType.FullName == "FMOD.Studio.EVENT_CALLBACK" &&
            EnsureCallbackAdapter(ctx, method.Parameters[1].ParameterType))
        {
            string mName = entryPoint == "FMOD_Studio_EventDescription_SetCallback"
                ? "M_EventDescription_SetCallback"
                : "M_EventInstance_SetCallback";
            var vWrapped = new VariableDefinition(ctx.FmodEventCallbackType);
            method.Body.Variables.Add(vWrapped);
            var cbTarget = new MethodReference(mName, MapReturnType(module, method.ReturnType), shimType) { HasThis = false };
            cbTarget.Parameters.Add(new ParameterDefinition(module.TypeSystem.IntPtr));
            cbTarget.Parameters.Add(new ParameterDefinition(ctx.FmodEventCallbackType));
            cbTarget.Parameters.Add(new ParameterDefinition(module.TypeSystem.UInt32));
            ILProcessor cil = method.Body.GetILProcessor();
            Instruction doCall = cil.Create(OpCodes.Ldarg_0);
            cil.Emit(OpCodes.Ldarg_1);
            cil.Emit(OpCodes.Brfalse, doCall);
            cil.Emit(OpCodes.Ldarg_1);
            cil.Emit(OpCodes.Newobj, ctx.CallbackAdapterCtor);
            cil.Emit(OpCodes.Ldftn, ctx.CallbackAdapterInvoke);
            cil.Emit(OpCodes.Newobj, ctx.FmodEventCallbackCtor);
            cil.Emit(OpCodes.Stloc, vWrapped);
            cil.Append(doCall);
            cil.Emit(OpCodes.Ldloc, vWrapped);
            cil.Emit(OpCodes.Ldarg_2);
            cil.Emit(OpCodes.Call, cbTarget);
            cil.Emit(OpCodes.Ret);
            return;
        }

        ILProcessor il = method.Body.GetILProcessor();
        TypeReference retType = MapReturnType(module, method.ReturnType);
        var target = new MethodReference(entryPoint, retType, shimType) { HasThis = false };

        foreach (ParameterDefinition p in method.Parameters)
        {
            TypeReference pt = p.ParameterType;
            if (pt.IsByReference)
            {
                TypeReference elem = ((ByReferenceType)pt).ElementType;
                if (elem.IsPrimitive || elem.FullName == "System.IntPtr")
                {
                    target.Parameters.Add(new ParameterDefinition(pt));
                    il.Emit(OpCodes.Ldarg, p);
                }
                else
                {
                    target.Parameters.Add(new ParameterDefinition(module.TypeSystem.IntPtr));
                    il.Emit(OpCodes.Ldarg, p);
                    il.Emit(OpCodes.Conv_U);
                }
            }
            else if (IsEnum(pt))
            {
                target.Parameters.Add(new ParameterDefinition(EnumUnderlyingType(module, pt)));
                il.Emit(OpCodes.Ldarg, p);
            }
            else if (pt.IsValueType && !pt.IsPrimitive && pt.FullName != "System.IntPtr")
            {
                target.Parameters.Add(new ParameterDefinition(module.TypeSystem.IntPtr));
                il.Emit(OpCodes.Ldarga, p);
                il.Emit(OpCodes.Conv_U);
            }
            else
            {
                target.Parameters.Add(new ParameterDefinition(pt));
                il.Emit(OpCodes.Ldarg, p);
            }
        }

        il.Emit(OpCodes.Call, target);
        il.Emit(OpCodes.Ret);
    }

    static void EmitStub(ModuleDefinition module, MethodDefinition method, MethodReference unsupportedRef, string entryPoint)
    {
        ILProcessor il = method.Body.GetILProcessor();
        foreach (ParameterDefinition p in method.Parameters)
        {
            if (!p.IsOut || !p.ParameterType.IsByReference) continue;
            TypeReference elem = ((ByReferenceType)p.ParameterType).ElementType;
            il.Emit(OpCodes.Ldarg, p);
            if (elem.IsValueType)
            {
                il.Emit(OpCodes.Initobj, elem);
            }
            else
            {
                il.Emit(OpCodes.Ldnull);
                il.Emit(OpCodes.Stind_Ref);
            }
        }

        il.Emit(OpCodes.Ldstr, entryPoint);
        il.Emit(OpCodes.Call, unsupportedRef);

        EmitDefaultReturn(method.Body, il, method.ReturnType);
        il.Emit(OpCodes.Ret);
    }

    static void EmitDefaultReturn(MethodBody body, ILProcessor il, TypeReference ret)
    {
        switch (ret.MetadataType)
        {
            case MetadataType.Void: return;
            case MetadataType.Boolean:
            case MetadataType.Char:
            case MetadataType.SByte:
            case MetadataType.Byte:
            case MetadataType.Int16:
            case MetadataType.UInt16:
            case MetadataType.Int32:
            case MetadataType.UInt32:
                il.Emit(OpCodes.Ldc_I4_0);
                return;
            case MetadataType.Int64:
            case MetadataType.UInt64:
                il.Emit(OpCodes.Ldc_I4_0);
                il.Emit(OpCodes.Conv_I8);
                return;
            case MetadataType.Single:
                il.Emit(OpCodes.Ldc_R4, 0f);
                return;
            case MetadataType.Double:
                il.Emit(OpCodes.Ldc_R8, 0.0);
                return;
            case MetadataType.IntPtr:
            case MetadataType.UIntPtr:
                il.Emit(OpCodes.Ldc_I4_0);
                il.Emit(OpCodes.Conv_I);
                return;
        }
        if (IsEnum(ret))
        {
            il.Emit(OpCodes.Ldc_I4_0);
            return;
        }
        if (ret.IsValueType || ret.IsGenericParameter)
        {
            var local = new VariableDefinition(ret);
            body.Variables.Add(local);
            il.Emit(OpCodes.Ldloca, local);
            il.Emit(OpCodes.Initobj, ret);
            il.Emit(OpCodes.Ldloc, local);
        }
        else
        {
            il.Emit(OpCodes.Ldnull);
        }
    }

    static TypeReference MapReturnType(ModuleDefinition module, TypeReference ret)
    {
        if (ret.FullName == "System.Boolean") return module.TypeSystem.Boolean;
        if (IsEnum(ret)) return EnumUnderlyingType(module, ret);
        return ret;
    }

    static bool IsEnum(TypeReference t)
    {
        try
        {
            TypeDefinition td = t.Resolve();
            return td != null && td.IsEnum;
        }
        catch
        {
            return false;
        }
    }

    static TypeReference EnumUnderlyingType(ModuleDefinition module, TypeReference t)
    {
        TypeDefinition td = t.Resolve();
        if (td != null)
        {
            FieldDefinition val = td.Fields.FirstOrDefault(f => !f.IsStatic && f.Name == "value__");
            if (val != null) return val.FieldType;
        }
        return module.TypeSystem.Int32;
    }

    static AssemblyNameReference EnsureAssemblyRef(ModuleDefinition module, string assemblyName)
    {
        AssemblyNameReference scope = module.AssemblyReferences.FirstOrDefault(
            a => string.Equals(a.Name, assemblyName, StringComparison.OrdinalIgnoreCase));
        if (scope == null)
        {
            scope = new AssemblyNameReference(assemblyName, new Version(0, 0, 0, 0));
            module.AssemblyReferences.Add(scope);
        }
        return scope;
    }

    static TypeReference FindOrMakeType(ModuleDefinition module, string ns, string typeName, string assemblyName)
    {
        TypeDefinition local = module.GetType(ns + "." + typeName);
        if (local != null) return local;
        AssemblyNameReference scope = EnsureAssemblyRef(module, assemblyName);
        return new TypeReference(ns, typeName, module, scope);
    }

    static IEnumerable<TypeDefinition> AllTypes(IEnumerable<TypeDefinition> types)
    {
        foreach (TypeDefinition t in types)
        {
            yield return t;
            if (t.HasNestedTypes)
                foreach (TypeDefinition n in AllTypes(t.NestedTypes))
                    yield return n;
        }
    }
}

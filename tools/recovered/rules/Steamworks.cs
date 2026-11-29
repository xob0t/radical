using System;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;
using Repairs;

// Repairs to Rewind's Steamworks.NET (MIT, as the game ships it), in the T2D port's rule style. The port stubs
// Steamworks out (Steam is offline on the Vita), so it never repaired it; Radical runs Steam as shipped on PC.
// Rule names start with "Steamworks_" (RecoveredRepairs.cs runs them on Steamworks only).
static partial class Rules
{
    // InteropHelp.UTF8StringHandle(string): `Marshal.AllocHGlobal(buffer.Length)`, which IL2CPP compiled into
    // a call through the import table to kernel32!GlobalAlloc(GMEM_FIXED, size) (16911824 is the RVA of the import's
    // name entry, 0 the flags, the byte array's length the size). The pointer goes into V3.
    static void Steamworks_UTF8StringHandleCtor(Engine e)
    {
        MethodRepair m = e.Method("Steamworks.InteropHelp/UTF8StringHandle::.ctor(String)", "97905fe2");
        m.Site("__call_indirect(16911824L, 0L,", "8f426db0")
         .With(il => il.Ldloc(1).Op(OpCodes.Ldlen).Op(OpCodes.Conv_I4).Call("System.Runtime.InteropServices.Marshal::AllocHGlobal(Int32)").Op(OpCodes.Conv_I8));
    }

    // SteamAPI.InitEx(out string): `IntPtr err = Marshal.AllocHGlobal(1024)` (GlobalAlloc through its import, into
    // V7), `result = NativeMethods.SteamInternal_SteamAPI_Init(versions, err)` (the P/Invoke Rewind lost; it kept the
    // SafeHandle marshaling around it, DangerousAddRef/GetHandle/Release on V2, which the P/Invoke's own marshaling
    // repeats harmlessly; the result goes to V9), and `Marshal.FreeHGlobal(err)` (GlobalFree). The marker before the
    // throw on a null handle (the marshaling's ArgumentNullException, 0x1800A0F70) is left: partial.
    static void Steamworks_SteamAPIInitEx(Engine e)
    {
        MethodRepair m = e.Method("Steamworks.SteamAPI::InitEx(String&)", "330b2315");
        m.Site("__call_indirect(16911824L, 0L, 1024L)", "dc7c07da")
         .With(il => il.I4(1024).Call("System.Runtime.InteropServices.Marshal::AllocHGlobal(Int32)").Op(OpCodes.Conv_I8));
        m.Site("__call_indirect(__pinvoke(), local11.DangerousGetHandle(), t#)", "40219b55")
         .With(il => il.Ldloc(2).Ldloc(7).Op(OpCodes.Conv_I).Call("Steamworks.NativeMethods::SteamInternal_SteamAPI_Init(UTF8StringHandle,IntPtr)").Op(OpCodes.Conv_I8));
        m.Site("__call_indirect(16911838L, t#)", "f4880385")
         .With(il => il.Ldloc(7).Op(OpCodes.Conv_I).Call("System.Runtime.InteropServices.Marshal::FreeHGlobal(IntPtr)"));
        m.Partial();
    }

    // InteropHelp.PtrToStringUTF8(IntPtr nativeUtf8): two inlined Marshal calls.
    // - `Marshal.ReadByte(nativeUtf8, len)` in the length loop (len is V0): the byte at nativeUtf8 + len.
    // - `Marshal.Copy(nativeUtf8, buffer, 0, len)` (buffer V1, its length V2): a memcpy to &buffer[0] of V2
    //   elements of one byte (the element size is Rewind's __undefined()), which cpblk is.
    static void Steamworks_InteropHelpPtrToStringUTF8(Engine e)
    {
        MethodRepair m = e.Method("Steamworks.InteropHelp::PtrToStringUTF8(IntPtr)", "e3f6b513");
        m.Site("__load1((conv.i8(m#) + nativeUtf8))", "be9b02e4")
         .With(il => il.Arg(0).Ldloc(0).Op(OpCodes.Conv_I).Op(OpCodes.Add).Op(OpCodes.Ldind_U1));
        m.Site("__Memcpy(&t#[0], nativeUtf8,", "4353fc2a")
         .With(il => il.Ldloc(1).I4(0).Emit(Instruction.Create(OpCodes.Ldelema, e.Module.TypeSystem.Byte)).Arg(0).Ldloc(2).Op(OpCodes.Cpblk));
    }

    // Not a marker: field marshaling Rewind can't see. IL2CPP keeps no FieldMarshal in global-metadata (it compiles
    // the marshaled layout into C++), so Rewind's RemoteStorageEnumerateUserSubscribedFilesResult_t has two plain
    // array fields where Steamworks.NET has `[MarshalAs(UnmanagedType.ByValArray, SizeConst = 50)]`. Packsize.Test()
    // checks Marshal.SizeOf of this struct against 616, which the shipped build passes and the recovered one failed
    // ("Packsize Test returned false"): 3 x 4 bytes, padding to 16, 50 x 8 (PublishedFileId_t), 50 x 4 (uint) = 616.
    static void Steamworks_SubscribedFilesMarshal(Engine e)
    {
        TypeDefinition t = e.Module.GetType("Steamworks.RemoteStorageEnumerateUserSubscribedFilesResult_t");
        if (t == null) throw new RepairException("no RemoteStorageEnumerateUserSubscribedFilesResult_t");
        foreach (string name in new[] { "m_rgPublishedFileId", "m_rgRTimeSubscribed" })
        {
            FieldDefinition f = t.Fields.Single(x => x.Name == name);
            if (f.HasMarshalInfo) throw new RepairException(name + " has marshaling now: Rewind recovers it; delete the rule");
            f.MarshalInfo = new FixedArrayMarshalInfo { Size = 50, ElementType = NativeType.None };
        }
    }

    // InteropHelp.UTF8StringHandle.ReleaseHandle(): `Marshal.FreeHGlobal(handle)`, kernel32!GlobalFree (16911838: its import name entry), as libil2cpp
    // implements Marshal.FreeHGlobal on Windows.
    static void Steamworks_UTF8StringHandleReleaseHandle(Engine e)
    {
        MethodRepair m = e.Method("Steamworks.InteropHelp/UTF8StringHandle::ReleaseHandle()", "a696e973");
        m.Site("__call_indirect(16911838L, this.handle)", "f9504344")
         .With(il => il.This().Ldfld("System.Runtime.InteropServices.SafeHandle::handle").Call("System.Runtime.InteropServices.Marshal::FreeHGlobal(IntPtr)"));
    }
}

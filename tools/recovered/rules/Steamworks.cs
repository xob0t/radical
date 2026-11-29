using System;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;
using Repairs;

// Repairs to Rewind's Steamworks.NET (MIT, as the game ships it), in the T2D port's rule style: markers keyed by
// Rewind's own text (a helper, an import's RVA, a P/Invoke shape), values taken from the marker's text or the
// user's recovered IL at build time, only the call a marker stands for put back. The port stubs Steamworks out
// (Steam is offline on the Vita), so it never repaired it; Radical runs Steam on PC.
// Rule names start with "Steamworks_" (RecoveredRepairs.cs runs them on Steamworks only).
//
// Two kernel32 imports recur: `__call_indirect(16911824L, flags, size)` and `__call_indirect(16911838L, p)`, where
// Rewind prints the RVA of the import's name entry (GlobalAlloc and GlobalFree in this build's import table). They
// are libil2cpp's Marshal.AllocHGlobal and FreeHGlobal on Windows, inlined.
static partial class Rules
{
    // InteropHelp.UTF8StringHandle(string): the GlobalAlloc marker, its size the byte array in V1's length (the
    // marker's conv.i8(t#.Length)); the pointer goes into V3.
    static void Steamworks_UTF8StringHandleCtor(Engine e)
    {
        MethodRepair m = e.Method("Steamworks.InteropHelp/UTF8StringHandle::.ctor(String)", "97905fe2");
        m.Site("__call_indirect(16911824L,", "8f426db0")
         .With(il => il.Ldloc(1).Op(OpCodes.Ldlen).Op(OpCodes.Conv_I4).Call("System.Runtime.InteropServices.Marshal::AllocHGlobal(Int32)").Op(OpCodes.Conv_I8));
    }

    // SteamAPI.InitEx(out string): the GlobalAlloc marker (its size the marker's third argument, into V7); the P/Invoke
    // marker NativeMethods.SteamInternal_SteamAPI_Init(handle, buffer), handle V2 and buffer V7, its result to V9
    // (Rewind kept the SafeHandle marshaling around it, DangerousAddRef/GetHandle/Release on V2, which the P/Invoke's
    // own marshaling repeats harmlessly); the GlobalFree marker on V7. The marker before the throw on a null handle
    // (the marshaling's ArgumentNullException, 0x1800A0F70) is left: partial.
    static void Steamworks_SteamAPIInitEx(Engine e)
    {
        MethodRepair m = e.Method("Steamworks.SteamAPI::InitEx(String&)", "330b2315");
        Site alloc = m.Site("__call_indirect(16911824L,", "dc7c07da");
        int size = checked((int)alloc.Marker.IntArg(2));
        alloc.With(il => il.I4(size).Call("System.Runtime.InteropServices.Marshal::AllocHGlobal(Int32)").Op(OpCodes.Conv_I8));
        m.Site("__call_indirect(__pinvoke(), local11.DangerousGetHandle(),", "40219b55")
         .With(il => il.Ldloc(2).Ldloc(7).Op(OpCodes.Conv_I).Call("Steamworks.NativeMethods::SteamInternal_SteamAPI_Init(UTF8StringHandle,IntPtr)").Op(OpCodes.Conv_I8));
        m.Site("__call_indirect(16911838L,", "f4880385")
         .With(il => il.Ldloc(7).Op(OpCodes.Conv_I).Call("System.Runtime.InteropServices.Marshal::FreeHGlobal(IntPtr)"));
        m.Partial();
    }

    // InteropHelp.PtrToStringUTF8(IntPtr): two inlined Marshal calls.
    // - The __load1 marker in the length loop: Marshal.ReadByte's read, the byte at the argument plus V0 (m#).
    // - The __Memcpy marker: Marshal.Copy's memcpy to element 0 of the byte array V1 from the argument, V2 elements
    //   of one byte (Rewind's __undefined() is the element size), which cpblk is.
    static void Steamworks_InteropHelpPtrToStringUTF8(Engine e)
    {
        MethodRepair m = e.Method("Steamworks.InteropHelp::PtrToStringUTF8(IntPtr)", "e3f6b513");
        m.Site("__load1(", "be9b02e4")
         .With(il => il.Arg(0).Ldloc(0).Op(OpCodes.Conv_I).Op(OpCodes.Add).Op(OpCodes.Ldind_U1));
        m.Site("__Memcpy(", "4353fc2a")
         .With(il => il.Ldloc(1).I4(0).Emit(Instruction.Create(OpCodes.Ldelema, e.Module.TypeSystem.Byte)).Arg(0).Ldloc(2).Op(OpCodes.Cpblk));
    }

    // InteropHelp.UTF8StringHandle.ReleaseHandle(): the GlobalFree marker on SafeHandle.handle.
    static void Steamworks_UTF8StringHandleReleaseHandle(Engine e)
    {
        MethodRepair m = e.Method("Steamworks.InteropHelp/UTF8StringHandle::ReleaseHandle()", "a696e973");
        m.Site("__call_indirect(16911838L,", "f9504344")
         .With(il => il.This().Ldfld("System.Runtime.InteropServices.SafeHandle::handle").Call("System.Runtime.InteropServices.Marshal::FreeHGlobal(IntPtr)"));
    }

    // Not a marker: field marshaling Rewind can't see. IL2CPP keeps no FieldMarshal in global-metadata (it compiles
    // the marshaled layout into C++), so Rewind's RemoteStorageEnumerateUserSubscribedFilesResult_t has two plain
    // array fields where Steamworks.NET marshals fixed-length arrays (ByValArray). The length is derived here from
    // the user's own Packsize.Test(), which compares Marshal.SizeOf of this struct with a constant: the struct's
    // scalar fields, padded to the arrays' 8-byte alignment, plus n elements of each array, must make that size.
    static void Steamworks_SubscribedFilesMarshal(Engine e)
    {
        TypeDefinition t = e.Module.GetType("Steamworks.RemoteStorageEnumerateUserSubscribedFilesResult_t");
        if (t == null) throw new RepairException("no RemoteStorageEnumerateUserSubscribedFilesResult_t");
        var arrays = t.Fields.Where(f => !f.IsStatic && f.FieldType.IsArray).ToList();
        var scalars = t.Fields.Where(f => !f.IsStatic && !f.FieldType.IsArray).ToList();
        if (arrays.Count != 2 || arrays.Any(f => f.HasMarshalInfo))
            throw new RepairException("RemoteStorageEnumerateUserSubscribedFilesResult_t's arrays changed (marshaling recovered now?): check and delete the rule");
        int expected = PacksizeConstant(e, t);
        int head = 0;
        foreach (FieldDefinition f in scalars) head += ScalarSize(f.FieldType);
        head = (head + 7) & ~7;
        int perElement = arrays.Sum(f => ScalarSize(((ArrayType)f.FieldType).ElementType));
        if (expected <= head || (expected - head) % perElement != 0)
            throw new RepairException("Packsize.Test's size " + expected + " doesn't fit the struct's layout");
        int n = (expected - head) / perElement;
        foreach (FieldDefinition f in arrays)
            f.MarshalInfo = new FixedArrayMarshalInfo { Size = n, ElementType = NativeType.None };
    }

    // The size Packsize.Test() compares with Marshal.SizeOf(typeof(<the struct>)): the integer constant compared
    // with the local the second SizeOf result is stored to.
    static int PacksizeConstant(Engine e, TypeDefinition structType)
    {
        MethodDefinition test = e.FindMethod("Steamworks.Packsize::Test()");
        if (test == null) throw new RepairException("no Steamworks.Packsize::Test()");
        var ins = test.Body.Instructions;
        int seenToken = -1;
        for (int i = 0; i < ins.Count; i++)
            if (ins[i].OpCode.Code == Code.Ldtoken && ins[i].Operand is TypeReference && ((TypeReference)ins[i].Operand).FullName == structType.FullName) { seenToken = i; break; }
        if (seenToken < 0) throw new RepairException("Packsize.Test() has no typeof of " + structType.Name);
        int sizeOf = -1;
        for (int i = seenToken; i < ins.Count; i++)
            if (ins[i].OpCode.Code == Code.Call && ins[i].Operand.ToString().Contains("Marshal::SizeOf")) { sizeOf = i; break; }
        if (sizeOf < 0 || sizeOf + 1 >= ins.Count) throw new RepairException("no SizeOf after the typeof in Packsize.Test()");
        object local = ins[sizeOf + 1].Operand;
        for (int i = sizeOf + 2; i + 1 < ins.Count; i++)
            if (ins[i].OpCode.Name.StartsWith("ldloc") && Equals(ins[i].Operand, local) && local != null && ins[i + 1].OpCode.Code == Code.Ldc_I4)
                return (int)ins[i + 1].Operand;
        throw new RepairException("no constant compared with the struct's size in Packsize.Test()");
    }

    static int ScalarSize(TypeReference t)
    {
        TypeDefinition d = t.Resolve();
        if (d != null && d.IsEnum) return ScalarSize(d.Fields.First(f => !f.IsStatic).FieldType);
        if (d != null && d.IsValueType && !t.IsPrimitive)
        {
            var fields = d.Fields.Where(f => !f.IsStatic).ToList();
            if (fields.Count == 1) return ScalarSize(fields[0].FieldType);
        }
        switch (t.MetadataType)
        {
            case MetadataType.Byte: case MetadataType.SByte: case MetadataType.Boolean: return 1;
            case MetadataType.Int16: case MetadataType.UInt16: case MetadataType.Char: return 2;
            case MetadataType.Int32: case MetadataType.UInt32: case MetadataType.Single: return 4;
            case MetadataType.Int64: case MetadataType.UInt64: case MetadataType.Double: return 8;
        }
        throw new RepairException("no fixed size for " + t.FullName);
    }
}

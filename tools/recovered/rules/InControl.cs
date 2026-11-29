using System;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;
using Repairs;

// Repairs to Rewind's InControl, in the T2D port's rule style (tools/downgrade/repairs in t2d-no-fate-vita,
// docs/repairs.md there): each rule names one method, keys each marker by its kind and a prefix of Rewind's
// text, pins the hashes of the IL around it, and puts back only what the marker stands for. The port replaces
// InControl with its own on the Vita, so it never repaired it; Radical runs InControl as shipped, from
// Rewind's IL. Rule names start with "InControl_" (RecoveredRepairs.cs runs them on InControl only).
static partial class Rules
{
    // InputDevice(string name, bool rawSticks): `GUID = Guid.NewGuid()`, inlined. The native code fills a
    // Guid on its stack with Interop.GetRandomBytes(&g, 16) and sets the version and variant bits; Rewind
    // keeps the bits and the call but loses the stack address (__frame()), which is the Guid local V0's.
    // The __unreachable() after the IndexOutOfRange throw goes by the family pattern.
    static void InControl_InputDeviceCtor(Engine e)
    {
        MethodRepair m = e.Method("InControl.InputDevice::.ctor(String,Boolean)", "b09761e6");
        m.Site("__frame()", "d362d84f").With(il => il.Emit(Instruction.Create(OpCodes.Ldloca, m.Method.Body.Variables[0])).Op(OpCodes.Conv_U));
        m.Families();
    }

    // InputManager.SetupInternal(): `Devices = devices.AsReadOnly()` and `ActiveDevices = activeDevices.AsReadOnly()`.
    // 0x180064C20 is List<T>.AsReadOnly's shared code, `new ReadOnlyCollection<T>(this)` inlined: an object of the
    // class in the method's rgctx, `list` stored at +0x10 with its write barrier, ArgumentNullException(list) on
    // null. Rewind keeps the list (the first argument) and loses the call; its int64 result goes through a local
    // (V11, V14) into the field. The call takes the marker and that local's store and load. __statics() (into V3,
    // never read) goes.
    static void InControl_InputManagerSetupInternal(Engine e)
    {
        MethodRepair m = e.Method("InControl.InputManager::SetupInternal()", "cfee9c54");
        FieldReference devices = Field(e, "InControl.InputManager", "devices");
        FieldReference active = Field(e, "InControl.InputManager", "activeDevices");
        m.Site("__native_0x180064C20(InputManager.devices,", "cc37d95d")
         .Replace(0, 2, il => il.Emit(Instruction.Create(OpCodes.Ldsfld, devices)).Emit(Instruction.Create(OpCodes.Callvirt, OnInstance(e, devices.FieldType, "AsReadOnly"))));
        m.Site("__native_0x180064C20(InputManager.activeDevices,", "ccb23181")
         .Replace(0, 2, il => il.Emit(Instruction.Create(OpCodes.Ldsfld, active)).Emit(Instruction.Create(OpCodes.Callvirt, OnInstance(e, active.FieldType, "AsReadOnly"))));
        m.Site("__statics()", "c5b64620").Delete();
    }

    // UnityMouseProvider.Update(): `Array.Copy(buttonPressed, lastButtonPressed, buttonPressed.Length)`, inlined into
    // the five-argument Copy (0x18086E7A5..805): for each array (V2, V3) the native code tests its class's rank
    // byte (`cmp byte [klass+0x132], 0`) and takes the lower bound from the bounds pointer at +0x10, 0 when it is
    // null. The rank test becomes the array's Rank. Both are bool[] vectors, which have no bounds: the bounds
    // pointer is 0, and the load of the lower bound behind it is dead and goes. The markers on the throw paths
    // (IndexOutOfRange, 0x1800B8380 and 0x1800B73D0) are left: partial.
    static void InControl_UnityMouseProviderUpdate(Engine e)
    {
        MethodRepair m = e.Method("InControl.UnityMouseProvider::Update()", "56960cc8");
        m.MayRemove("__load4(");
        m.Site("__undefined()", 0, "e6c10def").With(il => il.Ldloc(2).Callvirt("System.Array::get_Rank()"));
        m.Site("__undefined()", 0, "f9bd9afd").With(il => il.I8(0));
        m.Site("__undefined()", 0, "48ca83d0").With(il => il.Ldloc(3).Callvirt("System.Array::get_Rank()"));
        m.Site("__undefined()", 0, "c0180a13").With(il => il.I8(0));
        m.Partial();
    }

    // InputManager.AddDeviceManager(InputDeviceManager deviceManager): `var type = deviceManager.GetType()`.
    // Object.GetType is inlined to a read of the object's class; Rewind keeps the GetType() call but loses its
    // receiver (__undefined()), which is the argument.
    static void InControl_InputManagerAddDeviceManager(Engine e)
    {
        MethodRepair m = e.Method("InControl.InputManager::AddDeviceManager(InputDeviceManager)", "0329be92");
        m.Site("__undefined()", "5f69fd9f").With(il => il.Arg(0));
    }

    // InputManager.AddDeviceManager<T>(): `AddDeviceManager(new T())`. Before Activator.CreateInstance<T>() the shared
    // generic code tests whether its rgctx slot is initialized and, if not, issues a full fence (`lock or [rsp], 0`):
    // the lazy rgctx initialization's barrier. CreateInstance<T> resolves T itself, so the test reads as taken
    // (slot initialized), and the fence, which orders only that initialization, goes.
    static void InControl_InputManagerAddDeviceManagerT(Engine e)
    {
        MethodRepair m = e.Method("InControl.InputManager::AddDeviceManager()", "f1d57bf6");
        m.Site("__rgctx()", "ec3e0075").With(il => il.I8(1));
        m.Site("__atomic_or(__frame(), 0)", "e9ef7993").Delete();
    }

    // InputDeviceProfile.CreateInstanceOfType(string typeName), a silent error (no marker): `var type =
    // Type.GetType(typeName)`. IL2CPP compiles a Type.GetType(string) call into il2cpp_codegen_get_type (0x1800A1930
    // here, called with the string in rcx and Type.GetType's MethodInfo, metadata usage MD_12460, in r8), and Rewind
    // turns that into a call to the method itself, so the profile it "returns" is handed to
    // Activator.CreateInstance(Type) and the C++ doesn't compile. The call becomes Type.GetType(string), and V0 a Type.
    static void InControl_InputDeviceProfileCreateInstanceOfType(Engine e)
    {
        MethodRepair m = e.Method("InControl.InputDeviceProfile::CreateInstanceOfType(String)", "c01b8afc");
        m.Anchor(new[] { "ldarg.0", "call InControl.InputDeviceProfile::CreateInstanceOfType(System.String)", "stloc.0" }, 0, "9e4e13b0")
         .With(il => il.Arg(0).Call("System.Type::GetType(String)").Stloc(0));
        m.RetypeLocal(0, "System.Type");
    }

    // `systemDeviceProfiles.Add(profile)` in the two device managers. 0x180066270 is List<T>.Add's shared code
    // (`_version++`, then the element store when `_size < _items.Length`, else AddWithResize), which Rewind didn't
    // identify; its arguments are the list (this.systemDeviceProfiles) and the profile: the argument, or the local
    // the code just tested for null and IsSupportedOnThisPlatform (the marker's t#).
    static void ListAdd(Engine e, string method, string methodHash, string siteHash, Action<IL> item, bool partial)
    {
        MethodRepair m = e.Method(method, methodHash);
        string type = method.Substring(0, method.IndexOf("::"));
        FieldReference list = Field(e, type, "systemDeviceProfiles");
        MethodReference add = OnInstance(e, list.FieldType, "Add", 1);
        m.Site("__native_0x180066270(this.systemDeviceProfiles,", siteHash)
         .With(il => { il.This().Emit(Instruction.Create(OpCodes.Ldfld, list)); item(il); il.Emit(Instruction.Create(OpCodes.Callvirt, add)); });
        if (partial) m.Partial();
    }

    static void InControl_NativeInputDeviceManagerCtor(Engine e) { ListAdd(e, "InControl.NativeInputDeviceManager::.ctor()", "bbe67b3b", "0646b8bb", il => il.Ldloc(10), true); }
    static void InControl_NativeInputDeviceManagerAddSystemDeviceProfile(Engine e) { ListAdd(e, "InControl.NativeInputDeviceManager::AddSystemDeviceProfile(InputDeviceProfile)", "5963369c", "0a13515a", il => il.Arg(0), false); }
    static void InControl_NativeInputDeviceManagerAddSystemDeviceProfiles(Engine e) { ListAdd(e, "InControl.NativeInputDeviceManager::AddSystemDeviceProfiles()", "063d0e17", "c13fa5e1", il => il.Ldloc(1), false); }
    static void InControl_UnityInputDeviceManagerCtor(Engine e) { ListAdd(e, "InControl.UnityInputDeviceManager::.ctor()", "e63390af", "5a6f032b", il => il.Ldloc(4), false); }
    static void InControl_UnityInputDeviceManagerAddSystemDeviceProfile(Engine e) { ListAdd(e, "InControl.UnityInputDeviceManager::AddSystemDeviceProfile(InputDeviceProfile)", "5963369c", "0a13515a", il => il.Arg(0), false); }
    static void InControl_UnityInputDeviceManagerAddSystemDeviceProfiles(Engine e) { ListAdd(e, "InControl.UnityInputDeviceManager::AddSystemDeviceProfiles()", "069bd31b", "c13fa5e1", il => il.Ldloc(1), false); }

    static FieldReference Field(Engine e, string type, string name)
    {
        TypeDefinition t = e.Module.GetType(type);
        if (t == null) throw new RepairException("no type " + type);
        FieldDefinition f = t.Fields.FirstOrDefault(x => x.Name == name);
        if (f == null) throw new RepairException("no field " + type + "::" + name);
        return f;
    }

    // A method of a generic instance type (List<InputDevice>::AsReadOnly(), List<InputDeviceProfile>::Add(T)), which
    // the IL builder's member names don't spell; the overload is picked by its parameter count.
    static MethodReference OnInstance(Engine e, TypeReference instance, string name, int parameters = 0)
    {
        var git = instance as GenericInstanceType;
        if (git == null) throw new RepairException(instance.FullName + " is not a generic instance");
        MethodDefinition md = git.ElementType.Resolve().Methods.Single(x => x.Name == name && x.Parameters.Count == parameters);
        MethodReference open = e.Module.ImportReference(md);  // its signature, imported, in the open type's terms
        var r = new MethodReference(open.Name, open.ReturnType, e.Module.ImportReference(git))
        {
            HasThis = md.HasThis, ExplicitThis = md.ExplicitThis, CallingConvention = md.CallingConvention
        };
        foreach (ParameterDefinition p in open.Parameters) r.Parameters.Add(new ParameterDefinition(p.ParameterType));
        return r;
    }
}

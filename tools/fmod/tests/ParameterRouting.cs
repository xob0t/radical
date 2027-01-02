using System;
using System.IO;
using System.Text;

namespace Radical.Fmod
{
    static unsafe class ParameterRouting
    {
        static void Check(bool ok, string what)
        {
            if (!ok) throw new Exception(what);
        }

        static FmodParameterId ReadOnly(IntPtr desc, IntPtr instance, string name, int slot, uint flags)
        {
            // The common 2.01 prefix also fits in the 2.03 output buffer.
            FmodParameterDescription203 buffer = new FmodParameterDescription203();
            IntPtr address = (IntPtr)(&buffer);
            Check(FmodNative.FMOD_Studio_EventDescription_GetParameterDescriptionByIndex(desc, slot, address) == 0 &&
                  buffer.flags == flags, name + " flags by index");
            FmodParameterId id = buffer.id;
            IntPtr pid = (IntPtr)(&id);
            buffer.flags = 0;
            Check(FmodNative.M_EventDescription_GetParameterDescriptionByName(desc, name, address) == 0 &&
                  buffer.flags == flags, name + " flags by name");
            buffer.flags = 0;
            Check(FmodNative.FMOD_Studio_EventDescription_GetParameterDescriptionByID(desc, pid, address) == 0 &&
                  buffer.flags == flags, name + " flags by ID");
            byte[] key = Encoding.UTF8.GetBytes(name + "\0");
            Check(FmodNative.FMOD_Studio_EventInstance_SetParameterByName(instance, key, 0, false) == 31,
                  name + " read-only by name");
            Check(FmodNative.FMOD_Studio_EventInstance_SetParameterByID(instance, pid, 0, false) == 31,
                  name + " read-only by ID");
            Check(FmodNative.M_EventInstance_SetParameterByNameWithLabel(instance, name, "A", false) == 31,
                  name + " read-only by name and label");
            Check(FmodNative.M_EventInstance_SetParameterByIDWithLabel(instance, pid, "A", false) == 31,
                  name + " read-only by ID and label");
            return id;
        }

        static void Main(string[] args)
        {
            string json = File.ReadAllText(args[0]);
            var linked = FmodJson.Deserialize(json).events[0].parameterLinks[0];
            Check(linked.source == 1 && linked.target == 0 && linked.step[0] && !linked.step[1] &&
                  linked.x[2] == 1.5f && linked.y[2] == 1f && linked.y[3] == 4f, "mapped event slots");
            var events = FmodJson.Deserialize(
                "{\"events\":[{},{\"parameterLinks\":null},{\"parameterLinks\":[null,{\"unknown\":1}]}]}").events;
            Check(events[0].parameterLinks.Length == 0 && events[1].parameterLinks.Length == 0, "old export");
            foreach (var invalid in events[2].parameterLinks)
                Check(invalid.x.Length + invalid.y.Length + invalid.step.Length == 0 &&
                      invalid.source == -1 && invalid.target == -1, "absent fields");

            FmodConfig.LoadEventsJson = delegate { return json; };
            FmodRuntime.TestClearBusEffectsSink = delegate { };
            FmodRuntime.TestSetBusSink = delegate { };
            FmodRuntime.TestSetSourceBusSink = delegate { };
            IntPtr sys, desc, instance, other, writable;
            Check(FmodNative.FMOD_Studio_System_Create(out sys, 0x00020109u) == 0, "system");
            Check(FmodNative.FMOD_Studio_System_Initialize(sys, 32, 0u, 0u, IntPtr.Zero) == 0, "initialize");
            Check(FmodNative.M_System_GetEvent(sys, "event:/Linked", out desc) == 0, "linked description");
            Check(FmodNative.FMOD_Studio_EventDescription_CreateInstance(desc, out instance) == 0, "linked instance");
            // Linked playback reads live globals. Unstarted handles expose the raw user slot.
            Check(FmodNative.FMOD_Studio_EventInstance_Start(instance) == 0, "start linked instance");
            Check(FmodNative.M_System_GetEvent(sys, "event:/Writable", out other) == 0, "writable description");
            Check(FmodNative.FMOD_Studio_EventDescription_CreateInstance(other, out writable) == 0, "writable instance");

            foreach (var abi in new[] { FmodAbiVersion.V201, FmodAbiVersion.V203 })
            {
                FmodConfig.AbiVersion = abi;
                FmodParameterDescription203 buffer = new FmodParameterDescription203();
                IntPtr address = (IntPtr)(&buffer);
                Check(FmodNative.M_System_GetParameterDescriptionByName(sys, "Driver", address) == 0 &&
                      buffer.flags == 12, "global system flags");
                Check(FmodNative.M_System_SetParameterByName(sys, "Driver", 2, true) == 0, "set global");
                FmodParameterId driver = ReadOnly(desc, instance, "Driver", 1, 13);
                FmodParameterId local = ReadOnly(desc, instance, "Local", 0, 9);
                IntPtr source = (IntPtr)(&driver), target = (IntPtr)(&local);
                Check(FmodNative.FMOD_Studio_EventInstance_SetParameterByID(writable, source, 0, false) == 74,
                      "unrelated global must not be set through an instance");
                float value, final;
                Check(FmodNative.FMOD_Studio_System_GetParameterByID(sys, source, out value, out final) == 0 &&
                      value == 2f, "rejected writes leave global intact");
                Check(FmodNative.FMOD_Studio_EventInstance_GetParameterByID(instance, target, out value, out final) == 0 &&
                      value == 4f, "read mapped local");
                Check(FmodNative.FMOD_Studio_System_SetParameterByID(sys, source, 1f, true) == 0, "system ID writable");
                Check(FmodNative.M_EventInstance_GetParameterByName(instance, "Local", out value, out final) == 0 &&
                      value == 0f, "mapped local follows system writes");
                Check(FmodNative.FMOD_Studio_EventDescription_GetParameterDescriptionByID(other, target, address) == 0 &&
                      buffer.flags == 8, "same local writable without an event driver");
                Check(FmodNative.FMOD_Studio_EventInstance_SetParameterByID(writable, target, 3, false) == 0,
                      "ordinary local setter");
                Check(FmodNative.M_EventInstance_GetParameterByName(writable, "Local", out value, out final) == 0 &&
                      value == 3f, "ordinary local readback");
            }
            Console.WriteLine("PARAMETER_ROUTING_OK");
        }
    }
}

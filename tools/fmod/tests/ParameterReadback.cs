using System;
using System.Text;

namespace Radical.Fmod
{
    static unsafe class ParameterReadback
    {
        static void Check(bool ok, string what)
        {
            if (!ok) throw new Exception(what);
        }

        static readonly byte[] Local = Encoding.UTF8.GetBytes("Local\0");
        static readonly byte[] Global = Encoding.UTF8.GetBytes("Global\0");

        static void CheckEvent(IntPtr instance, byte[] name, IntPtr id, float user, float final)
        {
            float u, f;
            Check(FmodNative.FMOD_Studio_EventInstance_GetParameterByName(instance, name, out u, out f) == 0 &&
                  u == user && f == final, "event name " + Encoding.UTF8.GetString(name) + " got " + u + ", " + f);
            Check(FmodNative.FMOD_Studio_EventInstance_GetParameterByID(instance, id, out u, out f) == 0 &&
                  u == user && f == final, "event ID got " + u + ", " + f);
        }

        static void CheckGlobal(IntPtr sys, IntPtr id, float user, float final)
        {
            float u, f;
            Check(FmodNative.FMOD_Studio_System_GetParameterByName(sys, Global, out u, out f) == 0 &&
                  u == user && f == final, "system name got " + u + ", " + f);
            Check(FmodNative.FMOD_Studio_System_GetParameterByID(sys, id, out u, out f) == 0 &&
                  u == user && f == final, "system ID got " + u + ", " + f);
        }

        static void Main()
        {
            FmodConfig.AbiVersion = FmodAbiVersion.V201;
            FmodConfig.LoadEventsJson = delegate { return @"{
                ""parameters"":[
                    {""name"":""Global"",""global"":true,""maximum"":10,""defaultValue"":8},
                    {""name"":""Local"",""maximum"":1,""defaultValue"":1},
                    {""name"":""Driven"",""maximum"":10},
                    {""name"":""Mode"",""discrete"":true,""maximum"":3},
                    {""name"":""Step"",""discrete"":true,""maximum"":8,""global"":true}],
                ""events"":[{""path"":""event:/Test"",""snapshot"":-1,""parameters"":[1,0,2,3,4],
                    ""parameterLinks"":[{""source"":1,""target"":2,""x"":[0,10],""y"":[0,10]}]}]
            }"; };
            FmodRuntime.TestClearBusEffectsSink = delegate { };
            FmodRuntime.TestSetBusSink = delegate { };
            FmodRuntime.TestSetSourceBusSink = delegate { };
            IntPtr sys, desc, instance, next;
            Check(FmodNative.FMOD_Studio_System_Create(out sys, 0x00020109u) == 0, "system");
            Check(FmodNative.FMOD_Studio_System_Initialize(sys, 32, 0, 0, IntPtr.Zero) == 0, "initialize");
            Check(FmodNative.M_System_GetEvent(sys, "event:/Test", out desc) == 0, "event");
            Check(FmodNative.FMOD_Studio_EventDescription_CreateInstance(desc, out instance) == 0, "instance");
            FmodParameterDescription201 buffer = new FmodParameterDescription201();
            IntPtr address = (IntPtr)(&buffer);
            Check(FmodNative.FMOD_Studio_EventDescription_GetParameterDescriptionByIndex(desc, 0, address) == 0, "local");
            FmodParameterId local = buffer.id;
            IntPtr lid = (IntPtr)(&local);
            float u, f;
            Check(FmodNative.FMOD_Studio_System_GetParameterDescriptionByName(sys, Local, address) == 74, "local description name");
            Check(FmodNative.FMOD_Studio_System_GetParameterDescriptionByID(sys, lid, address) == 74, "local description ID");
            Check(FmodNative.FMOD_Studio_System_GetParameterByName(sys, Local, out u, out f) == 74, "local get name");
            Check(FmodNative.FMOD_Studio_System_GetParameterByID(sys, lid, out u, out f) == 74, "local get ID");
            Check(FmodNative.FMOD_Studio_System_SetParameterByName(sys, Local, 0, true) == 74, "local set name");
            Check(FmodNative.FMOD_Studio_System_SetParameterByID(sys, lid, 0, true) == 74, "local set ID");
            Check(FmodNative.M_System_SetParameterByNameWithLabel(sys, "Local", "A", true) == 74, "local label name");
            Check(FmodNative.M_System_SetParameterByIDWithLabel(sys, lid, "A", true) == 74, "local label ID");
            Check(FmodNative.M_System_GetParameterDescriptionByName(sys, "global", address) == 0, "global");
            FmodParameterId global = buffer.id;
            IntPtr gid = (IntPtr)(&global);
            Check(FmodNative.FMOD_Studio_System_GetParameterDescriptionByID(sys, gid, address) == 0, "global ID");
            CheckGlobal(sys, gid, 8, 8);
            CheckEvent(instance, Global, gid, 8, 0);
            CheckEvent(instance, Local, lid, 1, 0);
            Check(FmodNative.FMOD_Studio_EventInstance_SetParameterByName(instance, Local, -1, true) == 0, "clamp");
            CheckEvent(instance, Local, lid, 0, 0);
            Check(FmodNative.FMOD_Studio_EventInstance_SetParameterByID(instance, lid, 0.75f, true) == 0, "set local");
            CheckEvent(instance, Local, lid, 0.75f, 0);
            Check(FmodNative.FMOD_Studio_System_SetParameterByID(sys, gid, 4, true) == 0, "set global");
            CheckGlobal(sys, gid, 4, 8);
            CheckEvent(instance, Global, gid, 8, 0);
            Check(FmodNative.M_EventInstance_GetParameterByName(instance, "Driven", out u, out f) == 0 &&
                  u == 0 && f == 0, "unstarted driven slot");
            Check(FmodNative.M_EventInstance_SetParameterByName(instance, "Mode", 0.75f, true) == 0, "set discrete local");
            Check(FmodNative.M_System_SetParameterByName(sys, "Step", 6.75f, false) == 0, "set discrete global");
            Check(FmodNative.FMOD_Studio_System_Update(sys) == 0, "first update");
            CheckGlobal(sys, gid, 4, 4);
            CheckEvent(instance, Global, gid, 8, 4);
            CheckEvent(instance, Local, lid, 0.75f, 0.75f);
            Check(FmodNative.M_EventInstance_GetParameterByName(instance, "Mode", out u, out f) == 0 &&
                  u == 0.75f && f == 0, "discrete local preserves fractional request");
            Check(FmodNative.M_System_GetParameterByName(sys, "Step", out u, out f) == 0 &&
                  u == 6.75f && f == 6, "discrete global publishes the integer part");
            Check(FmodNative.M_EventInstance_GetParameterByName(instance, "Step", out u, out f) == 0 &&
                  u == 0 && f == 6, "discrete global on event");
            Check(FmodNative.FMOD_Studio_EventDescription_CreateInstance(desc, out next) == 0, "new instance");
            CheckEvent(next, Global, gid, 8, 0);
            Check(FmodNative.FMOD_Studio_System_SetParameterByName(sys, Global, 12, true) == 0, "change global");
            CheckGlobal(sys, gid, 10, 4);
            CheckEvent(instance, Global, gid, 8, 4);
            Check(FmodNative.FMOD_Studio_EventInstance_SetParameterByID(instance, lid, 0, false) == 0, "change local");
            Check(FmodNative.FMOD_Studio_EventInstance_SetParameterByID(instance, lid, 2, true) == 0, "change again");
            CheckEvent(instance, Local, lid, 1, 0.75f);
            Check(FmodNative.M_EventInstance_SetParameterByName(instance, "Mode", 1.75f, false) == 0, "change mode");
            Check(FmodNative.M_EventInstance_GetParameterByName(instance, "Mode", out u, out f) == 0 &&
                  u == 1.75f && f == 0, "previous discrete final");
            Check(FmodNative.FMOD_Studio_System_Update(sys) == 0, "second update");
            Check(FmodNative.M_EventInstance_GetParameterByName(instance, "Mode", out u, out f) == 0 &&
                  u == 1.75f && f == 1, "updated discrete final");
            CheckGlobal(sys, gid, 10, 10);
            CheckEvent(instance, Local, lid, 1, 1);
            CheckEvent(next, Global, gid, 8, 10);

            // Preserve live playback reads, then check that a pooled handle starts fresh.
            Check(FmodNative.FMOD_Studio_EventInstance_Start(instance) == 0, "start");
            CheckEvent(instance, Global, gid, 10, 10);
            Check(FmodNative.M_EventInstance_GetParameterByName(instance, "Mode", out u, out f) == 0 &&
                  u == 1.75f && f == 1.75f, "live reads unchanged");
            Check(FmodNative.M_EventInstance_GetParameterByName(instance, "Driven", out u, out f) == 0 &&
                  u == 10 && f == 10, "live driven slot");
            Check(FmodNative.FMOD_Studio_EventInstance_Stop(instance, 1) == 0, "stop");
            Check(FmodNative.FMOD_Studio_EventInstance_Release(instance) == 0, "release");
            Check(FmodNative.FMOD_Studio_EventDescription_CreateInstance(desc, out instance) == 0, "reuse");
            CheckEvent(instance, Global, gid, 8, 0);
            CheckEvent(instance, Local, lid, 1, 0);
            Check(FmodNative.M_EventInstance_GetParameterByName(instance, "Mode", out u, out f) == 0 &&
                  u == 0 && f == 0, "pooled mode reset");
            Check(FmodNative.FMOD_Studio_System_Update(sys) == 0, "update after reuse");
            CheckEvent(instance, Local, lid, 1, 1);
            Check(FmodNative.M_EventInstance_GetParameterByName(instance, "Mode", out u, out f) == 0 &&
                  u == 0 && f == 0, "pooled mode stays reset after update");
            Console.WriteLine("PARAMETER_READBACK_OK");
        }
    }
}

// Shared FMOD Studio 2.01 / 2.03 native API shim (fmodstudio -> Radical.Fmod.FmodNative) on Radical's
// zero-transcode FSB5 audio, mixer buses, timeline callbacks, and Core FFT DSP tap (C# 5).
//
// Supports BOTH:
//   1. Direct P/Invoke redirection (Mono mode: FMOD_Studio_* and FMOD5_* signatures with byte[]/IntPtr).
//   2. Active C# wrapper rewriting (IL2CPP/Rewind mode: M_* managed helpers taking string, out string,
//      FmodEventCallback, etc., bypassing Rewind P/Invoke marshaling gaps).
//
// Copyright (c) 2026 xob0t (MIT License).

using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;
using UnityEngine;

namespace Radical.Fmod
{
    public delegate int FmodEventCallback(uint type, IntPtr eventInstance, IntPtr parameters);

    [StructLayout(LayoutKind.Sequential)] struct FmodGuidData { public int Data1, Data2, Data3, Data4; }

    [StructLayout(LayoutKind.Sequential)] struct FmodVector { public float x, y, z; }

    [StructLayout(LayoutKind.Sequential)] struct FmodAttributes { public FmodVector position, velocity, forward, up; }

    [StructLayout(LayoutKind.Sequential)] struct FmodParameterId { public uint data1, data2; }

    // FMOD Studio 2.01 PARAMETER_DESCRIPTION (no trailing guid field).
    [StructLayout(LayoutKind.Sequential)] struct FmodParameterDescription201
    {
        public IntPtr name;
        public FmodParameterId id;
        public float minimum, maximum, defaultvalue;
        public int type;
        public uint flags;
    }

    // FMOD Studio 2.03 PARAMETER_DESCRIPTION (trailing 16-byte guid field).
    [StructLayout(LayoutKind.Sequential)] struct FmodParameterDescription203
    {
        public IntPtr name;
        public FmodParameterId id;
        public float minimum, maximum, defaultvalue;
        public int type;
        public uint flags;
        public FmodGuidData guid;
    }

    // FMOD.Studio.TIMELINE_MARKER_PROPERTIES C layout (identical in 2.01 and 2.03).
    [StructLayout(LayoutKind.Sequential)] struct FmodTimelineMarkerProperties
    {
        public IntPtr name;
        public int position;
    }

    // FMOD.Studio.TIMELINE_BEAT_PROPERTIES C layout (identical in 2.01 and 2.03).
    [StructLayout(LayoutKind.Sequential)] struct FmodTimelineBeatProperties
    {
        public int bar;
        public int beat;
        public int position;
        public float tempo;
        public int timesignatureupper;
        public int timesignaturelower;
    }

    // FMOD.Studio.ADVANCEDSETTINGS header (encryptionkey is IntPtr at offset 24 on both 32-bit and 64-bit).
    [StructLayout(LayoutKind.Sequential)] struct FmodStudioAdvancedSettings
    {
        public int cbsize;
        public int commandqueuesize;
        public int handleinitialsize;
        public int studioupdateperiod;
        public int idlesampledatapoolsize;
        public int streamingscheduledelay;
        public IntPtr encryptionkey;
    }

    public static unsafe class FmodNative
    {
        const int OK = 0, ERR_FILE_NOTFOUND = 18, ERR_INVALID_HANDLE = 30, ERR_INVALID_PARAM = 31, ERR_MEMORY = 38,
            ERR_TRUNCATED = 65, ERR_EVENT_ALREADY_LOADED = 70, ERR_EVENT_NOTFOUND = 74;
        const int KindSystem = 1, KindDescription = 2, KindInstance = 3, KindBus = 4, KindVca = 5, KindBank = 6,
            KindCore = 7, KindChannelGroup = 8, KindDsp = 9;
        const int DspTypeFft = 29;
        const int FftMaxChannels = 32;
        const uint ParameterTag = 0x52414446; // 'RADF'
        internal const uint CB_TIMELINE_MARKER = 0x00000800u;
        internal const uint CB_TIMELINE_BEAT = 0x00001000u;

        static readonly IntPtr SystemHandle = Handle(KindSystem, 0, 1), CoreHandle = Handle(KindCore, 0, 1);

        sealed class FmodDspSlot
        {
            public int Slot;
            public int Generation;
            public int DspType;
            public bool IsFft;
            public int WindowSize = 2048;
            public int WindowType = 3; // HANNING default
            public int AttachedBusIndex = -1;
            public bool AtInput;
            public bool TapAcquired;
            public float[] SpectrumBuf;
            public GCHandle SpectrumPin;
            public bool SpectrumPinned;
            public IntPtr FftStructPtr;
        }

        static bool initialized;
        static readonly Dictionary<string, int> eventByPath = new Dictionary<string, int>(StringComparer.OrdinalIgnoreCase);
        static readonly Dictionary<string, int> busByPath = new Dictionary<string, int>(StringComparer.OrdinalIgnoreCase);
        static readonly Dictionary<string, int> vcaByPath = new Dictionary<string, int>(StringComparer.OrdinalIgnoreCase);
        static readonly Dictionary<string, int> parameterByName = new Dictionary<string, int>(StringComparer.OrdinalIgnoreCase);
        static readonly Dictionary<GuidKey, IntPtr> byGuid = new Dictionary<GuidKey, IntPtr>();
        static readonly Dictionary<string, GuidKey> guidByPath = new Dictionary<string, GuidKey>(StringComparer.OrdinalIgnoreCase);
        static readonly Dictionary<string, IntPtr> utf8Cache = new Dictionary<string, IntPtr>(StringComparer.Ordinal);
        static bool[] bankLoaded = new bool[0];
        static IntPtr[] parameterNames = new IntPtr[0];
        static readonly List<FmodInstance> slots = new List<FmodInstance>();
        static readonly List<int> generations = new List<int>();
        static readonly Stack<int> freeSlots = new Stack<int>();
        static readonly Stack<FmodInstance> spare = new Stack<FmodInstance>();
        static readonly List<FmodDspSlot> dspSlots = new List<FmodDspSlot>();
        static readonly List<int> dspGenerations = new List<int>();
        static readonly Stack<int> freeDspSlots = new Stack<int>();
        static readonly Dictionary<int, List<int>> busAttachedDsps = new Dictionary<int, List<int>>();
        static readonly HashSet<string> reported = new HashSet<string>();
        static readonly List<FmodInstance> liveList = new List<FmodInstance>();

        struct GuidKey : IEquatable<GuidKey>
        {
            public int A, B, C, D;
            public bool Equals(GuidKey o) { return A == o.A && B == o.B && C == o.C && D == o.D; }
            public override bool Equals(object o) { return o is GuidKey && Equals((GuidKey)o); }
            public override int GetHashCode() { return A ^ (B * 31) ^ (C * 131) ^ (D * 1031); }
            public static GuidKey Of(int[] g) { return g != null && g.Length == 4 ? new GuidKey { A = g[0], B = g[1], C = g[2], D = g[3] } : new GuidKey(); }
        }

        static string Tag { get { return string.IsNullOrEmpty(FmodConfig.LogTag) ? "RADICAL_FMOD" : FmodConfig.LogTag; } }

        // ------------------------------------------------------------ handles

        static IntPtr Handle(int kind, int generation, int index)
        {
            return new IntPtr((kind << 28) | ((generation & 0xFFF) << 16) | (index & 0xFFFF));
        }

        static int KindOf(IntPtr handle) { return (int)((handle.ToInt64() >> 28) & 0xF); }

        static int IndexOf(IntPtr handle) { return (int)(handle.ToInt64() & 0xFFFF); }

        static int GenOf(IntPtr handle) { return (int)((handle.ToInt64() >> 16) & 0xFFF); }

        static FmodEvent EventOf(IntPtr handle)
        {
            if (!initialized || KindOf(handle) != KindDescription) return null;
            int index = IndexOf(handle);
            return index < FmodRuntime.Events.Length ? FmodRuntime.Events[index] : null;
        }

        static FmodInstance InstanceOf(IntPtr handle)
        {
            if (!initialized || KindOf(handle) != KindInstance) return null;
            int index = IndexOf(handle);
            if (index >= slots.Count || slots[index] == null) return null;
            return ((generations[index] & 0xFFF) == GenOf(handle)) ? slots[index] : null;
        }

        static FmodBus BusOf(IntPtr handle)
        {
            if (!initialized || KindOf(handle) != KindBus) return null;
            int index = IndexOf(handle);
            return index < FmodRuntime.Buses.Length ? FmodRuntime.Buses[index] : null;
        }

        static int ChannelGroupBusIndexOf(IntPtr handle)
        {
            if (!initialized || KindOf(handle) != KindChannelGroup) return -1;
            int index = IndexOf(handle);
            return index < FmodRuntime.Buses.Length ? index : (index == 0 ? 0 : -1);
        }

        static FmodBus ChannelGroupBusOf(IntPtr handle)
        {
            int idx = ChannelGroupBusIndexOf(handle);
            return idx >= 0 && idx < FmodRuntime.Buses.Length ? FmodRuntime.Buses[idx] : null;
        }

        static FmodDspSlot DspOf(IntPtr handle)
        {
            if (KindOf(handle) != KindDsp) return null;
            int index = IndexOf(handle);
            if (index >= dspSlots.Count || dspSlots[index] == null) return null;
            return ((dspGenerations[index] & 0xFFF) == GenOf(handle)) ? dspSlots[index] : null;
        }

        static int VcaOf(IntPtr handle)
        {
            if (!initialized || KindOf(handle) != KindVca) return -1;
            int index = IndexOf(handle);
            return index < FmodRuntime.VcaVolumes.Length ? index : -1;
        }

        static int BankOf(IntPtr handle)
        {
            if (!initialized || KindOf(handle) != KindBank) return -1;
            int index = IndexOf(handle);
            return index < bankLoaded.Length && bankLoaded[index] ? index : -1;
        }

        static IntPtr DescriptionHandle(FmodEvent ev) { return Handle(KindDescription, 0, ev.Index); }

        static IntPtr InstanceHandle(FmodInstance instance) { return Handle(KindInstance, generations[instance.Slot], instance.Slot); }

        internal static IntPtr HandleFor(FmodInstance instance)
        {
            if (instance == null || instance.Slot < 0 || instance.Slot >= slots.Count || slots[instance.Slot] != instance)
                return IntPtr.Zero;
            return InstanceHandle(instance);
        }

        static FmodInstance Allocate(FmodEvent ev)
        {
            FmodInstance instance = spare.Count > 0 ? spare.Pop() : new FmodInstance();
            int slot;
            if (freeSlots.Count > 0) slot = freeSlots.Pop();
            else
            {
                slot = slots.Count;
                slots.Add(null);
                generations.Add(1);
            }
            if (slot > 0xFFFF)
            {
                Report("more than 65535 event instances alive");
                return null;
            }
            slots[slot] = instance;
            instance.Slot = slot;
            instance.Generation = generations[slot];
            instance.Reset(ev);
            return instance;
        }

        internal static FmodInstance CreateChild(FmodEvent ev, FmodInstance parent)
        {
            FmodInstance child = Allocate(ev);
            if (child == null) return null;
            child.Parent = parent;
            child.MarkInternal();
            return child;
        }

        internal static void Recycle(FmodInstance instance)
        {
            if (instance.Slot < 0 || instance.Slot >= slots.Count || slots[instance.Slot] != instance) return;
            FmodRuntime.Untrack(instance);
            if (instance.Event != null) instance.Event.Playing.Remove(instance);
            generations[instance.Slot]++;
            slots[instance.Slot] = null;
            freeSlots.Push(instance.Slot);
            instance.Slot = -1;
            instance.Generation++;
            instance.Parent = null;
            instance.Callback = null;
            instance.CallbackMask = 0u;
            spare.Push(instance);
        }

        internal static List<FmodInstance> LiveInstances()
        {
            liveList.Clear();
            for (int i = 0; i < slots.Count; i++)
                if (slots[i] != null) liveList.Add(slots[i]);
            return liveList;
        }

        // ------------------------------------------------------------ callbacks

        internal static IntPtr AllocUtf8Cached(string text)
        {
            string key = text ?? "";
            IntPtr ptr;
            if (utf8Cache.TryGetValue(key, out ptr)) return ptr;
            byte[] bytes = Encoding.UTF8.GetBytes(key);
            ptr = Marshal.AllocHGlobal(bytes.Length + 1);
            if (bytes.Length > 0) Marshal.Copy(bytes, 0, ptr, bytes.Length);
            Marshal.WriteByte(ptr, bytes.Length, 0);
            utf8Cache[key] = ptr;
            return ptr;
        }

        internal static void FireMarkerCallback(FmodInstance inst, string name, int posMs)
        {
            FmodEventCallback cb = inst.Callback;
            if (cb == null || (inst.CallbackMask & CB_TIMELINE_MARKER) == 0u) return;
            FmodTimelineMarkerProperties props = new FmodTimelineMarkerProperties
            {
                name = AllocUtf8Cached(name),
                position = posMs,
            };
            cb(CB_TIMELINE_MARKER, HandleFor(inst), (IntPtr)(&props));
        }

        internal static void FireBeatCallback(FmodInstance inst, int bar, int beat, int posMs, float tempo, int upper, int lower)
        {
            FmodEventCallback cb = inst.Callback;
            if (cb == null || (inst.CallbackMask & CB_TIMELINE_BEAT) == 0u) return;
            FmodTimelineBeatProperties props = new FmodTimelineBeatProperties
            {
                bar = bar,
                beat = beat,
                position = posMs,
                tempo = tempo,
                timesignatureupper = upper,
                timesignaturelower = lower,
            };
            cb(CB_TIMELINE_BEAT, HandleFor(inst), (IntPtr)(&props));
        }

        static FmodEventCallback CallbackFromIntPtr(IntPtr fnPtr)
        {
            if (fnPtr == IntPtr.Zero) return null;
            try
            {
                return (FmodEventCallback)Marshal.GetDelegateForFunctionPointer(fnPtr, typeof(FmodEventCallback));
            }
            catch (Exception)
            {
                Report("native function-pointer EVENT_CALLBACK unsupported on this runtime");
                return null;
            }
        }

        // ------------------------------------------------------------ strings and structs

        static readonly Dictionary<int, KeyValuePair<byte[], string>> textCache = new Dictionary<int, KeyValuePair<byte[], string>>();

        static string Text(byte[] bytes)
        {
            if (bytes == null) return "";
            int length = 0, hash = 17;
            while (length < bytes.Length && bytes[length] != 0)
            {
                hash = hash * 31 + bytes[length];
                length++;
            }
            hash ^= length;
            KeyValuePair<byte[], string> cached;
            if (textCache.TryGetValue(hash, out cached) && cached.Key.Length == length)
            {
                bool same = true;
                for (int i = 0; i < length && same; i++) same = cached.Key[i] == bytes[i];
                if (same) return cached.Value;
            }
            string text = Encoding.UTF8.GetString(bytes, 0, length);
            var copy = new byte[length];
            Array.Copy(bytes, copy, length);
            if (textCache.Count > 4096) textCache.Clear();
            textCache[hash] = new KeyValuePair<byte[], string>(copy, text);
            return text;
        }

        static string ReadUtf8Ptr(IntPtr ptr)
        {
            if (ptr == IntPtr.Zero) return "";
            int len = 0;
            while (Marshal.ReadByte(ptr, len) != 0 && len < 4096) len++;
            if (len == 0) return "";
            byte[] buf = new byte[len];
            Marshal.Copy(ptr, buf, 0, len);
            return Encoding.UTF8.GetString(buf);
        }

        static int WriteText(string text, IntPtr buffer, int size, out int retrieved)
        {
            byte[] bytes = Encoding.UTF8.GetBytes(text ?? "");
            retrieved = bytes.Length + 1;
            if (buffer == IntPtr.Zero || size <= 0) return OK;
            int count = Math.Min(bytes.Length, size - 1);
            Marshal.Copy(bytes, 0, buffer, count);
            Marshal.WriteByte(buffer, count, 0);
            return count < bytes.Length ? ERR_TRUNCATED : OK;
        }

        static void WriteGuid(IntPtr address, int[] guid)
        {
            if (address == IntPtr.Zero) return;
            var g = new FmodGuidData();
            if (guid != null && guid.Length == 4)
            {
                g.Data1 = guid[0];
                g.Data2 = guid[1];
                g.Data3 = guid[2];
                g.Data4 = guid[3];
            }
            *(FmodGuidData*)address = g;
        }

        static GuidKey ReadGuid(IntPtr address)
        {
            if (address == IntPtr.Zero) return new GuidKey();
            FmodGuidData g = *(FmodGuidData*)address;
            return new GuidKey { A = g.Data1, B = g.Data2, C = g.Data3, D = g.Data4 };
        }

        static void WriteInt(IntPtr address, int value)
        {
            if (address != IntPtr.Zero) *(int*)address = value;
        }

        static int ParameterIndex(IntPtr idAddress)
        {
            if (idAddress == IntPtr.Zero || FmodRuntime.Data == null) return -1;
            FmodParameterId id = *(FmodParameterId*)idAddress;
            int index = (int)id.data1 - 1;
            return id.data2 == ParameterTag && index >= 0 && index < FmodRuntime.Data.parameters.Length ? index : -1;
        }

        static int WriteParameter(int index, IntPtr address)
        {
            if (address == IntPtr.Zero) return ERR_INVALID_PARAM;
            if (index < 0) return ERR_EVENT_NOTFOUND;
            FmodParameterData data = FmodRuntime.Data.parameters[index];
            if (parameterNames[index] == IntPtr.Zero)
                parameterNames[index] = AllocUtf8Cached(data.name);
            FmodParameterId pid = new FmodParameterId { data1 = (uint)(index + 1), data2 = ParameterTag };
            int ptype = data.distance ? 1 : 0;
            uint pflags = (data.global ? 4u : 0u) | (data.discrete ? 8u : 0u) | (data.labeled ? 0x10u : 0u) | (data.distance ? 3u : 0u);
            if (FmodConfig.AbiVersion == FmodAbiVersion.V201)
            {
                *(FmodParameterDescription201*)address = new FmodParameterDescription201
                {
                    name = parameterNames[index],
                    id = pid,
                    minimum = data.minimum,
                    maximum = data.maximum,
                    defaultvalue = data.defaultValue,
                    type = ptype,
                    flags = pflags,
                };
            }
            else
            {
                var description = new FmodParameterDescription203
                {
                    name = parameterNames[index],
                    id = pid,
                    minimum = data.minimum,
                    maximum = data.maximum,
                    defaultvalue = data.defaultValue,
                    type = ptype,
                    flags = pflags,
                };
                int[] g = data.guid;
                if (g != null && g.Length == 4)
                    description.guid = new FmodGuidData { Data1 = g[0], Data2 = g[1], Data3 = g[2], Data4 = g[3] };
                *(FmodParameterDescription203*)address = description;
            }
            return OK;
        }

        static void Report(string what)
        {
            if (reported.Add(what)) Debug.Log(Tag + " " + what);
        }

        public static void Unsupported(string entryPoint)
        {
            if (reported.Add(entryPoint)) Debug.Log(Tag + " unsupported " + entryPoint + ": returns OK");
        }

        static void Initialize()
        {
            if (initialized) return;
            byGuid.Clear();
            eventByPath.Clear();
            busByPath.Clear();
            vcaByPath.Clear();
            guidByPath.Clear();
            parameterByName.Clear();
            FmodRuntime.Initialize();
            FmodData data = FmodRuntime.Data;
            for (int i = 0; i < data.events.Length; i++)
            {
                FmodEventData ev = data.events[i];
                byGuid[GuidKey.Of(ev.guid)] = Handle(KindDescription, 0, i);
                if (ev.path.Length == 0) continue;
                eventByPath[ev.path] = i;
                guidByPath[ev.path] = GuidKey.Of(ev.guid);
            }
            for (int i = 0; i < data.buses.Length; i++)
            {
                byGuid[GuidKey.Of(data.buses[i].guid)] = Handle(KindBus, 0, i);
                if (data.buses[i].path.Length == 0) continue;
                busByPath[data.buses[i].path] = i;
                guidByPath[data.buses[i].path] = GuidKey.Of(data.buses[i].guid);
            }
            for (int i = 0; i < data.vcas.Length; i++)
            {
                byGuid[GuidKey.Of(data.vcas[i].guid)] = Handle(KindVca, 0, i);
                vcaByPath[data.vcas[i].path] = i;
                guidByPath[data.vcas[i].path] = GuidKey.Of(data.vcas[i].guid);
            }
            for (int i = 0; i < data.parameters.Length; i++)
            {
                string name = data.parameters[i].name;
                int known;
                if (!parameterByName.TryGetValue(name, out known) || (!data.parameters[known].global && data.parameters[i].global))
                    parameterByName[name] = i;
                guidByPath["parameter:/" + name] = GuidKey.Of(data.parameters[i].guid);
            }
            parameterNames = new IntPtr[data.parameters.Length];
            bankLoaded = new bool[data.banks.Length + 1];
            initialized = true;
        }

        // Resets static state for pure-C# unit tests.
        internal static void ResetForTests()
        {
            initialized = false;
            byGuid.Clear();
            eventByPath.Clear();
            busByPath.Clear();
            vcaByPath.Clear();
            guidByPath.Clear();
            parameterByName.Clear();
            slots.Clear();
            generations.Clear();
            freeSlots.Clear();
            spare.Clear();
            for (int i = 0; i < dspSlots.Count; i++)
            {
                if (dspSlots[i] != null) FreeDspResources(dspSlots[i]);
            }
            dspSlots.Clear();
            dspGenerations.Clear();
            freeDspSlots.Clear();
            busAttachedDsps.Clear();
            bankLoaded = new bool[0];
            parameterNames = new IntPtr[0];
        }

        static int BankIndex(string file)
        {
            string name = file.Replace('\\', '/');
            int slash = name.LastIndexOf('/');
            if (slash >= 0) name = name.Substring(slash + 1);
            if (name.EndsWith(".bank", StringComparison.OrdinalIgnoreCase)) name = name.Substring(0, name.Length - 5);
            if (name.StartsWith("bank:/", StringComparison.OrdinalIgnoreCase)) name = name.Substring(6);
            if (name.EndsWith(".strings", StringComparison.OrdinalIgnoreCase)) return FmodRuntime.Data.banks.Length;
            for (int i = 0; i < FmodRuntime.Data.banks.Length; i++)
                if (string.Equals(FmodRuntime.Data.banks[i], name, StringComparison.OrdinalIgnoreCase)) return i;
            return -1;
        }

        static string BankName(int index)
        {
            return index < FmodRuntime.Data.banks.Length ? FmodRuntime.Data.banks[index] : "Master.strings";
        }

        // ------------------------------------------------------------ Studio::System

        public static int FMOD_Studio_ParseID(byte[] idstring, IntPtr id)
        {
            return M_ParseID(Text(idstring), id);
        }

        public static int M_ParseID(string idstring, IntPtr id)
        {
            Guid guid;
            try { guid = new Guid(idstring ?? ""); }
            catch (FormatException) { return ERR_INVALID_PARAM; }
            byte[] b = guid.ToByteArray();
            WriteGuid(id, new[] { BitConverter.ToInt32(b, 0), BitConverter.ToInt32(b, 4), BitConverter.ToInt32(b, 8), BitConverter.ToInt32(b, 12) });
            return OK;
        }

        public static int FMOD_Studio_System_Create(out IntPtr system, uint headerversion)
        {
            system = SystemHandle;
            return OK;
        }

        public static bool FMOD_Studio_System_IsValid(IntPtr system) { return system == SystemHandle; }

        public static int FMOD_Studio_System_SetAdvancedSettings(IntPtr system, IntPtr settings)
        {
            if (settings != IntPtr.Zero)
            {
                FmodStudioAdvancedSettings adv = *(FmodStudioAdvancedSettings*)settings;
                if (adv.encryptionkey != IntPtr.Zero)
                {
                    string key = ReadUtf8Ptr(adv.encryptionkey);
                    if (!string.IsNullOrEmpty(key)) FmodRuntime.ApplyFsb5Key(key);
                }
            }
            return OK;
        }

        public static int M_System_SetAdvancedSettings(IntPtr system, IntPtr settings, string encryptionKey)
        {
            if (!string.IsNullOrEmpty(encryptionKey))
                FmodRuntime.ApplyFsb5Key(encryptionKey);
            else if (settings != IntPtr.Zero)
                FMOD_Studio_System_SetAdvancedSettings(system, settings);
            return OK;
        }

        public static int FMOD_Studio_System_Initialize(IntPtr system, int maxchannels, uint studioflags, uint flags, IntPtr extradriverdata)
        {
            Initialize();
            return OK;
        }

        public static int FMOD_Studio_System_Release(IntPtr system) { return OK; }

        public static int FMOD_Studio_System_Update(IntPtr system)
        {
            if (initialized) FmodRuntime.Update();
            return OK;
        }

        public static int FMOD_Studio_System_FlushCommands(IntPtr system) { return OK; }

        public static int FMOD_Studio_System_FlushSampleLoading(IntPtr system) { return OK; }

        public static int FMOD_Studio_System_GetCoreSystem(IntPtr system, out IntPtr coresystem)
        {
            coresystem = CoreHandle;
            return OK;
        }

        public static int FMOD_Studio_System_GetEvent(IntPtr system, byte[] path, out IntPtr _event)
        {
            return M_System_GetEvent(system, Text(path), out _event);
        }

        public static int M_System_GetEvent(IntPtr system, string path, out IntPtr _event)
        {
            Initialize();
            int index;
            _event = eventByPath.TryGetValue(path ?? "", out index) ? Handle(KindDescription, 0, index) : IntPtr.Zero;
            return _event != IntPtr.Zero ? OK : ERR_EVENT_NOTFOUND;
        }

        public static int FMOD_Studio_System_GetBus(IntPtr system, byte[] path, out IntPtr bus)
        {
            return M_System_GetBus(system, Text(path), out bus);
        }

        public static int M_System_GetBus(IntPtr system, string path, out IntPtr bus)
        {
            Initialize();
            int index;
            string text = path ?? "";
            bus = busByPath.TryGetValue(text, out index) ? Handle(KindBus, 0, index) : IntPtr.Zero;
            if (bus == IntPtr.Zero) Report("no bus " + text);
            return bus != IntPtr.Zero ? OK : ERR_EVENT_NOTFOUND;
        }

        public static int FMOD_Studio_System_GetVCA(IntPtr system, byte[] path, out IntPtr vca)
        {
            return M_System_GetVCA(system, Text(path), out vca);
        }

        public static int M_System_GetVCA(IntPtr system, string path, out IntPtr vca)
        {
            Initialize();
            int index;
            string text = path ?? "";
            vca = vcaByPath.TryGetValue(text, out index) ? Handle(KindVca, 0, index) : IntPtr.Zero;
            if (vca == IntPtr.Zero) Report("no VCA " + text);
            return vca != IntPtr.Zero ? OK : ERR_EVENT_NOTFOUND;
        }

        public static int FMOD_Studio_System_GetBank(IntPtr system, byte[] path, out IntPtr bank)
        {
            return M_System_GetBank(system, Text(path), out bank);
        }

        public static int M_System_GetBank(IntPtr system, string path, out IntPtr bank)
        {
            Initialize();
            int index = BankIndex(path ?? "");
            bank = index >= 0 && bankLoaded[index] ? Handle(KindBank, 0, index) : IntPtr.Zero;
            return bank != IntPtr.Zero ? OK : ERR_EVENT_NOTFOUND;
        }

        static int ById(IntPtr id, int kind, out IntPtr handle)
        {
            Initialize();
            IntPtr found;
            handle = byGuid.TryGetValue(ReadGuid(id), out found) && KindOf(found) == kind ? found : IntPtr.Zero;
            return handle != IntPtr.Zero ? OK : ERR_EVENT_NOTFOUND;
        }

        public static int FMOD_Studio_System_GetEventByID(IntPtr system, IntPtr id, out IntPtr _event) { return ById(id, KindDescription, out _event); }

        public static int FMOD_Studio_System_GetBusByID(IntPtr system, IntPtr id, out IntPtr bus) { return ById(id, KindBus, out bus); }

        public static int FMOD_Studio_System_GetVCAByID(IntPtr system, IntPtr id, out IntPtr vca) { return ById(id, KindVca, out vca); }

        public static int FMOD_Studio_System_LookupID(IntPtr system, byte[] path, IntPtr id)
        {
            return M_System_LookupID(system, Text(path), id);
        }

        public static int M_System_LookupID(IntPtr system, string path, IntPtr id)
        {
            Initialize();
            GuidKey key;
            string text = path ?? "";
            if (!guidByPath.TryGetValue(text, out key))
            {
                Report("no path " + text);
                return ERR_EVENT_NOTFOUND;
            }
            WriteGuid(id, new[] { key.A, key.B, key.C, key.D });
            return OK;
        }

        public static int FMOD_Studio_System_LookupPath(IntPtr system, IntPtr id, IntPtr path, int size, out int retrieved)
        {
            Initialize();
            GuidKey key = ReadGuid(id);
            foreach (KeyValuePair<string, GuidKey> entry in guidByPath)
                if (entry.Value.Equals(key)) return WriteText(entry.Key, path, size, out retrieved);
            retrieved = 0;
            return ERR_EVENT_NOTFOUND;
        }

        public static int M_System_LookupPath(IntPtr system, IntPtr id, out string path)
        {
            Initialize();
            GuidKey key = ReadGuid(id);
            foreach (KeyValuePair<string, GuidKey> entry in guidByPath)
                if (entry.Value.Equals(key)) { path = entry.Key; return OK; }
            path = "";
            return ERR_EVENT_NOTFOUND;
        }

        static int GlobalByName(string name)
        {
            int index;
            return parameterByName.TryGetValue(name ?? "", out index) ? index : -1;
        }

        public static int FMOD_Studio_System_GetParameterDescriptionByName(IntPtr system, byte[] name, IntPtr parameter)
        {
            return M_System_GetParameterDescriptionByName(system, Text(name), parameter);
        }

        public static int M_System_GetParameterDescriptionByName(IntPtr system, string name, IntPtr parameter)
        {
            Initialize();
            int index = GlobalByName(name);
            return WriteParameter(index >= 0 && FmodRuntime.Data.parameters[index].global ? index : -1, parameter);
        }

        public static int FMOD_Studio_System_GetParameterDescriptionByID(IntPtr system, IntPtr id, IntPtr parameter)
        {
            Initialize();
            return WriteParameter(ParameterIndex(id), parameter);
        }

        public static int FMOD_Studio_System_GetParameterDescriptionCount(IntPtr system, out int count)
        {
            Initialize();
            count = 0;
            foreach (FmodParameterData p in FmodRuntime.Data.parameters) if (p.global) count++;
            return OK;
        }

        static int SetGlobal(int index, float value)
        {
            if (index < 0) return ERR_EVENT_NOTFOUND;
            FmodParameterData data = FmodRuntime.Data.parameters[index];
            float clamped = Mathf.Clamp(value, data.minimum, data.maximum);
            if (FmodRuntime.Globals[index] != clamped)
            {
                FmodRuntime.Globals[index] = clamped;
                FmodRuntime.StateRevision++;
            }
            return OK;
        }

        public static int FMOD_Studio_System_SetParameterByName(IntPtr system, byte[] name, float value, bool ignoreseekspeed)
        {
            return M_System_SetParameterByName(system, Text(name), value, ignoreseekspeed);
        }

        public static int M_System_SetParameterByName(IntPtr system, string name, float value, bool ignoreseekspeed)
        {
            Initialize();
            int index = GlobalByName(name);
            if (index < 0) Report("no global parameter " + (name ?? ""));
            return SetGlobal(index, value);
        }

        public static int FMOD_Studio_System_SetParameterByID(IntPtr system, IntPtr id, float value, bool ignoreseekspeed)
        {
            Initialize();
            return SetGlobal(ParameterIndex(id), value);
        }

        public static int FMOD_Studio_System_SetParameterByNameWithLabel(IntPtr system, byte[] name, byte[] label, bool ignoreseekspeed)
        {
            return M_System_SetParameterByNameWithLabel(system, Text(name), Text(label), ignoreseekspeed);
        }

        public static int M_System_SetParameterByNameWithLabel(IntPtr system, string name, string label, bool ignoreseekspeed)
        {
            Initialize();
            int index = GlobalByName(name);
            return SetGlobal(index, LabelValue(index, label));
        }

        public static int FMOD_Studio_System_SetParameterByIDWithLabel(IntPtr system, IntPtr id, byte[] label, bool ignoreseekspeed)
        {
            return M_System_SetParameterByIDWithLabel(system, id, Text(label), ignoreseekspeed);
        }

        public static int M_System_SetParameterByIDWithLabel(IntPtr system, IntPtr id, string label, bool ignoreseekspeed)
        {
            Initialize();
            int index = ParameterIndex(id);
            return SetGlobal(index, LabelValue(index, label));
        }

        public static int M_System_SetParametersByIDs(IntPtr system, IntPtr ids, float[] values, int count, bool ignoreseekspeed)
        {
            Initialize();
            if (ids == IntPtr.Zero || values == null) return ERR_INVALID_PARAM;
            FmodParameterId* arr = (FmodParameterId*)ids;
            int n = Math.Min(count, values.Length);
            for (int i = 0; i < n; i++)
            {
                FmodParameterId id = arr[i];
                int index = (int)id.data1 - 1;
                if (id.data2 == ParameterTag && index >= 0 && index < FmodRuntime.Data.parameters.Length)
                    SetGlobal(index, values[i]);
            }
            return OK;
        }

        static float LabelValue(int index, string label)
        {
            if (index < 0) return 0f;
            FmodParameterData data = FmodRuntime.Data.parameters[index];
            if (data.labels != null)
                for (int i = 0; i < data.labels.Length; i++)
                    if (string.Equals(data.labels[i], label, StringComparison.OrdinalIgnoreCase)) return data.minimum + i;
            return data.defaultValue;
        }

        public static int FMOD_Studio_System_GetParameterByName(IntPtr system, byte[] name, out float value, out float finalvalue)
        {
            return M_System_GetParameterByName(system, Text(name), out value, out finalvalue);
        }

        public static int M_System_GetParameterByName(IntPtr system, string name, out float value, out float finalvalue)
        {
            Initialize();
            int index = GlobalByName(name);
            value = finalvalue = index >= 0 ? FmodRuntime.Globals[index] : 0f;
            return index >= 0 ? OK : ERR_EVENT_NOTFOUND;
        }

        public static int FMOD_Studio_System_GetParameterByID(IntPtr system, IntPtr id, out float value, out float finalvalue)
        {
            Initialize();
            int index = ParameterIndex(id);
            value = finalvalue = index >= 0 ? FmodRuntime.Globals[index] : 0f;
            return index >= 0 ? OK : ERR_EVENT_NOTFOUND;
        }

        public static int FMOD_Studio_System_GetNumListeners(IntPtr system, out int numlisteners)
        {
            numlisteners = 1;
            return OK;
        }

        public static int FMOD_Studio_System_SetNumListeners(IntPtr system, int numlisteners) { return OK; }

        public static int FMOD_Studio_System_SetListenerAttributes(IntPtr system, int listener, IntPtr attributes, IntPtr attenuation)
        {
            if (listener != 0 || attributes == IntPtr.Zero) return OK;
            FmodVector p = attenuation != IntPtr.Zero ? *(FmodVector*)attenuation : ((FmodAttributes*)attributes)->position;
            FmodRuntime.ListenerPosition = new Vector3(p.x, p.y, p.z);
            FmodRuntime.ListenerSet = true;
            return OK;
        }

        public static int FMOD_Studio_System_GetListenerAttributes(IntPtr system, int listener, IntPtr attributes, IntPtr attenuation)
        {
            if (attributes == IntPtr.Zero) return ERR_INVALID_PARAM;
            Vector3 v = FmodRuntime.ListenerPosition;
            var a = new FmodAttributes();
            a.position = new FmodVector { x = v.x, y = v.y, z = v.z };
            a.forward = new FmodVector { z = 1f };
            a.up = new FmodVector { y = 1f };
            *(FmodAttributes*)attributes = a;
            if (attenuation != IntPtr.Zero) *(FmodVector*)attenuation = a.position;
            return OK;
        }

        public static int FMOD_Studio_System_LoadBankFile(IntPtr system, byte[] filename, uint flags, out IntPtr bank)
        {
            return M_System_LoadBankFile(system, Text(filename), flags, out bank);
        }

        public static int M_System_LoadBankFile(IntPtr system, string filename, uint flags, out IntPtr bank)
        {
            Initialize();
            string file = filename ?? "";
            int index = BankIndex(file);
            bank = IntPtr.Zero;
            if (index < 0)
            {
                Report("no bank " + file);
                return ERR_FILE_NOTFOUND;
            }
            bank = Handle(KindBank, 0, index);
            if (bankLoaded[index]) return ERR_EVENT_ALREADY_LOADED;
            bankLoaded[index] = true;
            return OK;
        }

        public static int FMOD_Studio_System_LoadBankMemory(IntPtr system, IntPtr buffer, int length, int mode, uint flags, out IntPtr bank)
        {
            bank = IntPtr.Zero;
            Report("loadBankMemory: banks load by file path only");
            return ERR_FILE_NOTFOUND;
        }

        public static int FMOD_Studio_System_UnloadAll(IntPtr system)
        {
            for (int i = 0; i < bankLoaded.Length; i++) bankLoaded[i] = false;
            return OK;
        }

        public static int FMOD_Studio_System_GetBankCount(IntPtr system, out int count)
        {
            count = 0;
            for (int i = 0; i < bankLoaded.Length; i++) if (bankLoaded[i]) count++;
            return OK;
        }

        public static int FMOD_Studio_System_GetBankList(IntPtr system, IntPtr[] array, int capacity, out int count)
        {
            count = 0;
            for (int i = 0; i < bankLoaded.Length && array != null && count < capacity && count < array.Length; i++)
                if (bankLoaded[i]) array[count++] = Handle(KindBank, 0, i);
            return OK;
        }

        // ------------------------------------------------------------ Studio::EventDescription

        public static bool FMOD_Studio_EventDescription_IsValid(IntPtr eventdescription) { return EventOf(eventdescription) != null; }

        public static int FMOD_Studio_EventDescription_GetID(IntPtr eventdescription, IntPtr id)
        {
            FmodEvent ev = EventOf(eventdescription);
            if (ev == null) return ERR_INVALID_HANDLE;
            WriteGuid(id, ev.Data.guid);
            return OK;
        }

        public static int FMOD_Studio_EventDescription_GetPath(IntPtr eventdescription, IntPtr path, int size, out int retrieved)
        {
            FmodEvent ev = EventOf(eventdescription);
            retrieved = 0;
            return ev == null ? ERR_INVALID_HANDLE : WriteText(ev.Data.path, path, size, out retrieved);
        }

        public static int M_EventDescription_GetPath(IntPtr eventdescription, out string path)
        {
            FmodEvent ev = EventOf(eventdescription);
            path = ev != null ? ev.Data.path : "";
            return ev != null ? OK : ERR_INVALID_HANDLE;
        }

        public static int FMOD_Studio_EventDescription_GetParameterDescriptionCount(IntPtr eventdescription, out int count)
        {
            FmodEvent ev = EventOf(eventdescription);
            count = ev != null ? ev.Data.parameters.Length : 0;
            return ev != null ? OK : ERR_INVALID_HANDLE;
        }

        public static int FMOD_Studio_EventDescription_GetParameterDescriptionByIndex(IntPtr eventdescription, int index, IntPtr parameter)
        {
            FmodEvent ev = EventOf(eventdescription);
            if (ev == null) return ERR_INVALID_HANDLE;
            if (index < 0 || index >= ev.Data.parameters.Length) return ERR_INVALID_PARAM;
            return WriteParameter(ev.Data.parameters[index], parameter);
        }

        static int EventParameter(FmodEvent ev, string name)
        {
            int[] slots = ev.Data.parameters;
            int count = slots.Length;
            if (count == 0) return -1;
            if (count <= 4)
            {
                FmodParameterData[] all = FmodRuntime.Data.parameters;
                for (int i = 0; i < count; i++)
                {
                    string pname = all[slots[i]].name;
                    if (object.ReferenceEquals(pname, name) || string.Equals(pname, name, StringComparison.OrdinalIgnoreCase))
                        return i;
                }
                return -1;
            }
            Dictionary<string, int> map = ev.ParameterByName;
            if (map == null)
            {
                map = new Dictionary<string, int>(count, StringComparer.OrdinalIgnoreCase);
                FmodParameterData[] all = FmodRuntime.Data.parameters;
                for (int i = 0; i < count; i++)
                {
                    string pname = all[slots[i]].name;
                    if (!map.ContainsKey(pname)) map[pname] = i;
                }
                ev.ParameterByName = map;
            }
            int found;
            return map.TryGetValue(name, out found) ? found : -1;
        }

        public static int FMOD_Studio_EventDescription_GetParameterDescriptionByName(IntPtr eventdescription, byte[] name, IntPtr parameter)
        {
            return M_EventDescription_GetParameterDescriptionByName(eventdescription, Text(name), parameter);
        }

        public static int M_EventDescription_GetParameterDescriptionByName(IntPtr eventdescription, string name, IntPtr parameter)
        {
            FmodEvent ev = EventOf(eventdescription);
            if (ev == null) return ERR_INVALID_HANDLE;
            int slot = EventParameter(ev, name ?? "");
            return WriteParameter(slot >= 0 ? ev.Data.parameters[slot] : -1, parameter);
        }

        public static int FMOD_Studio_EventDescription_GetParameterDescriptionByID(IntPtr eventdescription, IntPtr id, IntPtr parameter)
        {
            FmodEvent ev = EventOf(eventdescription);
            if (ev == null) return ERR_INVALID_HANDLE;
            int index = ParameterIndex(id);
            return WriteParameter(index >= 0 && Array.IndexOf(ev.Data.parameters, index) >= 0 ? index : -1, parameter);
        }

        static int Label(int index, int labelindex, IntPtr label, int size, out int retrieved)
        {
            retrieved = 0;
            if (index < 0) return ERR_EVENT_NOTFOUND;
            string[] labels = FmodRuntime.Data.parameters[index].labels;
            if (labels == null || labelindex < 0 || labelindex >= labels.Length) return ERR_INVALID_PARAM;
            return WriteText(labels[labelindex], label, size, out retrieved);
        }

        static int LabelManaged(int index, int labelindex, out string label)
        {
            label = "";
            if (index < 0) return ERR_EVENT_NOTFOUND;
            string[] labels = FmodRuntime.Data.parameters[index].labels;
            if (labels == null || labelindex < 0 || labelindex >= labels.Length) return ERR_INVALID_PARAM;
            label = labels[labelindex] ?? "";
            return OK;
        }

        public static int FMOD_Studio_EventDescription_GetParameterLabelByIndex(IntPtr eventdescription, int index, int labelindex, IntPtr label, int size, out int retrieved)
        {
            FmodEvent ev = EventOf(eventdescription);
            retrieved = 0;
            if (ev == null) return ERR_INVALID_HANDLE;
            return Label(index >= 0 && index < ev.Data.parameters.Length ? ev.Data.parameters[index] : -1, labelindex, label, size, out retrieved);
        }

        public static int M_EventDescription_GetParameterLabelByIndex(IntPtr eventdescription, int index, int labelindex, out string label)
        {
            FmodEvent ev = EventOf(eventdescription);
            label = "";
            if (ev == null) return ERR_INVALID_HANDLE;
            return LabelManaged(index >= 0 && index < ev.Data.parameters.Length ? ev.Data.parameters[index] : -1, labelindex, out label);
        }

        public static int FMOD_Studio_EventDescription_GetParameterLabelByName(IntPtr eventdescription, byte[] name, int labelindex, IntPtr label, int size, out int retrieved)
        {
            FmodEvent ev = EventOf(eventdescription);
            retrieved = 0;
            if (ev == null) return ERR_INVALID_HANDLE;
            int slot = EventParameter(ev, Text(name));
            return Label(slot >= 0 ? ev.Data.parameters[slot] : -1, labelindex, label, size, out retrieved);
        }

        public static int M_EventDescription_GetParameterLabelByName(IntPtr eventdescription, string name, int labelindex, out string label)
        {
            FmodEvent ev = EventOf(eventdescription);
            label = "";
            if (ev == null) return ERR_INVALID_HANDLE;
            int slot = EventParameter(ev, name ?? "");
            return LabelManaged(slot >= 0 ? ev.Data.parameters[slot] : -1, labelindex, out label);
        }

        public static int FMOD_Studio_EventDescription_GetParameterLabelByID(IntPtr eventdescription, IntPtr id, int labelindex, IntPtr label, int size, out int retrieved)
        {
            return Label(ParameterIndex(id), labelindex, label, size, out retrieved);
        }

        public static int M_EventDescription_GetParameterLabelByID(IntPtr eventdescription, IntPtr id, int labelindex, out string label)
        {
            return LabelManaged(ParameterIndex(id), labelindex, out label);
        }

        public static int FMOD_Studio_EventDescription_GetLength(IntPtr eventdescription, out int length)
        {
            FmodEvent ev = EventOf(eventdescription);
            length = ev != null ? ev.Data.length / 48 : 0;
            return ev != null ? OK : ERR_INVALID_HANDLE;
        }

        // FMOD 2.01 separate min/max distance entry points.
        public static int FMOD_Studio_EventDescription_GetMinimumDistance(IntPtr eventdescription, out float distance)
        {
            FmodEvent ev = EventOf(eventdescription);
            distance = ev != null ? ev.Data.minDistance : 0f;
            return ev != null ? OK : ERR_INVALID_HANDLE;
        }

        public static int FMOD_Studio_EventDescription_GetMaximumDistance(IntPtr eventdescription, out float distance)
        {
            FmodEvent ev = EventOf(eventdescription);
            distance = ev != null ? ev.Data.maxDistance : 0f;
            return ev != null ? OK : ERR_INVALID_HANDLE;
        }

        // FMOD 2.03 combined min/max distance entry point.
        public static int FMOD_Studio_EventDescription_GetMinMaxDistance(IntPtr eventdescription, out float min, out float max)
        {
            FmodEvent ev = EventOf(eventdescription);
            min = ev != null ? ev.Data.minDistance : 0f;
            max = ev != null ? ev.Data.maxDistance : 0f;
            return ev != null ? OK : ERR_INVALID_HANDLE;
        }

        public static int FMOD_Studio_EventDescription_GetSoundSize(IntPtr eventdescription, out float size)
        {
            size = 0f;
            return EventOf(eventdescription) != null ? OK : ERR_INVALID_HANDLE;
        }

        public static int FMOD_Studio_EventDescription_IsSnapshot(IntPtr eventdescription, out bool snapshot)
        {
            FmodEvent ev = EventOf(eventdescription);
            snapshot = ev != null && ev.Data.snapshot >= 0;
            return ev != null ? OK : ERR_INVALID_HANDLE;
        }

        public static int FMOD_Studio_EventDescription_IsOneshot(IntPtr eventdescription, out bool oneshot)
        {
            FmodEvent ev = EventOf(eventdescription);
            oneshot = ev != null && ev.Data.oneshot && ev.Data.snapshot < 0;
            return ev != null ? OK : ERR_INVALID_HANDLE;
        }

        public static int FMOD_Studio_EventDescription_IsStream(IntPtr eventdescription, out bool isStream)
        {
            FmodEvent ev = EventOf(eventdescription);
            if (ev != null) FmodRuntime.EventClips(ev);
            isStream = ev != null && ev.Streams;
            return ev != null ? OK : ERR_INVALID_HANDLE;
        }

        public static int FMOD_Studio_EventDescription_Is3D(IntPtr eventdescription, out bool is3D)
        {
            FmodEvent ev = EventOf(eventdescription);
            is3D = ev != null && ev.Data.is3D;
            return ev != null ? OK : ERR_INVALID_HANDLE;
        }

        public static int FMOD_Studio_EventDescription_IsDopplerEnabled(IntPtr eventdescription, out bool doppler)
        {
            doppler = false;
            return EventOf(eventdescription) != null ? OK : ERR_INVALID_HANDLE;
        }

        // FMOD 2.01 HasCue / FMOD 2.03 HasSustainPoint.
        public static int FMOD_Studio_EventDescription_HasCue(IntPtr eventdescription, out bool cue)
        {
            cue = false;
            return EventOf(eventdescription) != null ? OK : ERR_INVALID_HANDLE;
        }

        public static int FMOD_Studio_EventDescription_HasSustainPoint(IntPtr eventdescription, out bool sustainPoint)
        {
            sustainPoint = false;
            return EventOf(eventdescription) != null ? OK : ERR_INVALID_HANDLE;
        }

        public static int FMOD_Studio_EventDescription_CreateInstance(IntPtr eventdescription, out IntPtr instance)
        {
            FmodEvent ev = EventOf(eventdescription);
            instance = IntPtr.Zero;
            if (ev == null) return ERR_INVALID_HANDLE;
            FmodInstance created = Allocate(ev);
            if (created == null) return ERR_MEMORY;
            if (ev.Data.snapshot < 0) FmodRuntime.LoadClips(ev);
            instance = InstanceHandle(created);
            return OK;
        }

        public static int FMOD_Studio_EventDescription_GetInstanceCount(IntPtr eventdescription, out int count)
        {
            FmodEvent ev = EventOf(eventdescription);
            count = 0;
            if (ev == null) return ERR_INVALID_HANDLE;
            for (int i = 0; i < slots.Count; i++)
                if (slots[i] != null && slots[i].Event == ev && slots[i].Parent == null && !slots[i].Released) count++;
            return OK;
        }

        public static int FMOD_Studio_EventDescription_GetInstanceList(IntPtr eventdescription, IntPtr[] array, int capacity, out int count)
        {
            FmodEvent ev = EventOf(eventdescription);
            count = 0;
            if (ev == null) return ERR_INVALID_HANDLE;
            for (int i = 0; i < slots.Count && array != null && count < capacity && count < array.Length; i++)
                if (slots[i] != null && slots[i].Event == ev && slots[i].Parent == null && !slots[i].Released) array[count++] = InstanceHandle(slots[i]);
            return OK;
        }

        internal static void PreloadEventDescription(IntPtr eventdescription, int sceneHandle, bool respectBudget)
        {
            FmodEvent ev = EventOf(eventdescription);
            if (ev != null) FmodRuntime.PreloadClips(ev, sceneHandle, respectBudget);
        }

        public static int FMOD_Studio_EventDescription_LoadSampleData(IntPtr eventdescription)
        {
            FmodEvent ev = EventOf(eventdescription);
            if (ev == null) return ERR_INVALID_HANDLE;
            ev.SampleRefs++;
            FmodRuntime.LoadClips(ev);
            return OK;
        }

        public static int FMOD_Studio_EventDescription_UnloadSampleData(IntPtr eventdescription)
        {
            FmodEvent ev = EventOf(eventdescription);
            if (ev == null) return ERR_INVALID_HANDLE;
            if (ev.SampleRefs > 0) ev.SampleRefs--;
            return OK;
        }

        public static int FMOD_Studio_EventDescription_GetSampleLoadingState(IntPtr eventdescription, IntPtr state)
        {
            FmodEvent ev = EventOf(eventdescription);
            if (ev == null) return ERR_INVALID_HANDLE;
            WriteInt(state, FmodRuntime.ClipsLoaded(ev) ? 3 : (ev.SampleRefs > 0 || ev.Playing.Count > 0 ? 2 : 1));
            return OK;
        }

        public static int FMOD_Studio_EventDescription_ReleaseAllInstances(IntPtr eventdescription)
        {
            FmodEvent ev = EventOf(eventdescription);
            if (ev == null) return ERR_INVALID_HANDLE;
            for (int i = 0; i < slots.Count; i++)
            {
                FmodInstance instance = slots[i];
                if (instance == null || instance.Event != ev || instance.Parent != null) continue;
                instance.Stop(true);
                instance.Release();
            }
            return OK;
        }

        public static int FMOD_Studio_EventDescription_SetCallback(IntPtr eventdescription, IntPtr callback, uint callbackmask)
        {
            return M_EventDescription_SetCallback(eventdescription, CallbackFromIntPtr(callback), callbackmask);
        }

        public static int M_EventDescription_SetCallback(IntPtr eventdescription, FmodEventCallback callback, uint callbackmask)
        {
            FmodEvent ev = EventOf(eventdescription);
            if (ev == null) return ERR_INVALID_HANDLE;
            ev.Callback = callback;
            ev.CallbackMask = callback != null ? callbackmask : 0u;
            return OK;
        }

        public static int FMOD_Studio_EventDescription_GetUserData(IntPtr eventdescription, out IntPtr userdata)
        {
            userdata = IntPtr.Zero;
            return EventOf(eventdescription) != null ? OK : ERR_INVALID_HANDLE;
        }

        public static int FMOD_Studio_EventDescription_SetUserData(IntPtr eventdescription, IntPtr userdata)
        {
            return EventOf(eventdescription) != null ? OK : ERR_INVALID_HANDLE;
        }

        // ------------------------------------------------------------ Studio::EventInstance

        public static bool FMOD_Studio_EventInstance_IsValid(IntPtr _event) { return InstanceOf(_event) != null; }

        public static int FMOD_Studio_EventInstance_GetDescription(IntPtr _event, out IntPtr description)
        {
            FmodInstance instance = InstanceOf(_event);
            description = instance != null ? DescriptionHandle(instance.Event) : IntPtr.Zero;
            return instance != null ? OK : ERR_INVALID_HANDLE;
        }

        public static int FMOD_Studio_EventInstance_GetSystem(IntPtr _event, out IntPtr system)
        {
            system = SystemHandle;
            return InstanceOf(_event) != null ? OK : ERR_INVALID_HANDLE;
        }

        public static int FMOD_Studio_EventInstance_GetVolume(IntPtr _event, out float volume, IntPtr zero)
        {
            float final;
            return FMOD_Studio_EventInstance_GetVolume(_event, out volume, out final);
        }

        public static int FMOD_Studio_EventInstance_GetVolume(IntPtr _event, out float volume, out float finalvolume)
        {
            FmodInstance instance = InstanceOf(_event);
            volume = instance != null ? instance.Volume : 0f;
            finalvolume = instance != null ? instance.FinalVolume : 0f;
            return instance != null ? OK : ERR_INVALID_HANDLE;
        }

        public static int FMOD_Studio_EventInstance_SetVolume(IntPtr _event, float volume)
        {
            FmodInstance instance = InstanceOf(_event);
            if (instance == null) return ERR_INVALID_HANDLE;
            float clamped = Mathf.Max(0f, volume);
            if (instance.Volume != clamped)
            {
                instance.Volume = clamped;
                instance.MarkDirty();
                instance.NotifyStandbyStateChanged();
            }
            return OK;
        }

        public static int FMOD_Studio_EventInstance_GetPitch(IntPtr _event, out float pitch, IntPtr zero)
        {
            float final;
            return FMOD_Studio_EventInstance_GetPitch(_event, out pitch, out final);
        }

        public static int FMOD_Studio_EventInstance_GetPitch(IntPtr _event, out float pitch, out float finalpitch)
        {
            FmodInstance instance = InstanceOf(_event);
            pitch = finalpitch = instance != null ? instance.Pitch : 1f;
            return instance != null ? OK : ERR_INVALID_HANDLE;
        }

        public static int FMOD_Studio_EventInstance_SetPitch(IntPtr _event, float pitch)
        {
            FmodInstance instance = InstanceOf(_event);
            if (instance == null) return ERR_INVALID_HANDLE;
            float clamped = Mathf.Clamp(pitch, 0.01f, 8f);
            if (instance.Pitch != clamped)
            {
                instance.Pitch = clamped;
                instance.MarkDirty();
            }
            return OK;
        }

        public static int FMOD_Studio_EventInstance_Get3DAttributes(IntPtr _event, IntPtr attributes)
        {
            FmodInstance instance = InstanceOf(_event);
            if (instance == null) return ERR_INVALID_HANDLE;
            if (attributes == IntPtr.Zero) return ERR_INVALID_PARAM;
            var a = new FmodAttributes();
            a.position = new FmodVector { x = instance.Position.x, y = instance.Position.y, z = instance.Position.z };
            a.forward = new FmodVector { z = 1f };
            a.up = new FmodVector { y = 1f };
            *(FmodAttributes*)attributes = a;
            return OK;
        }

        public static int FMOD_Studio_EventInstance_Set3DAttributes(IntPtr _event, IntPtr attributes)
        {
            FmodInstance instance = InstanceOf(_event);
            if (instance == null) return ERR_INVALID_HANDLE;
            if (attributes == IntPtr.Zero) return ERR_INVALID_PARAM;
            FmodVector p = ((FmodAttributes*)attributes)->position;
            if (instance.Position.x != p.x || instance.Position.y != p.y || instance.Position.z != p.z)
            {
                instance.Position = new Vector3(p.x, p.y, p.z);
                instance.MarkDirty();
                instance.NotifyStandbyStateChanged();
            }
            return OK;
        }

        public static int FMOD_Studio_EventInstance_GetProperty(IntPtr _event, int index, out float value)
        {
            FmodInstance instance = InstanceOf(_event);
            value = -1f;
            if (instance == null) return ERR_INVALID_HANDLE;
            if (index == 3) value = instance.MinDistance >= 0 ? instance.MinDistance : instance.Event.Data.minDistance;
            else if (index == 4) value = instance.MaxDistance >= 0 ? instance.MaxDistance : instance.Event.Data.maxDistance;
            else if (index == 5) value = instance.Event.Data.cooldown;
            return OK;
        }

        public static int FMOD_Studio_EventInstance_SetProperty(IntPtr _event, int index, float value)
        {
            FmodInstance instance = InstanceOf(_event);
            if (instance == null) return ERR_INVALID_HANDLE;
            if (index == 3 && instance.MinDistance != value) { instance.MinDistance = value; instance.MarkDirty(); instance.NotifyStandbyStateChanged(); }
            else if (index == 4 && instance.MaxDistance != value) { instance.MaxDistance = value; instance.MarkDirty(); instance.NotifyStandbyStateChanged(); }
            return OK;
        }

        public static int FMOD_Studio_EventInstance_GetPaused(IntPtr _event, out bool paused)
        {
            FmodInstance instance = InstanceOf(_event);
            paused = instance != null && instance.Paused;
            return instance != null ? OK : ERR_INVALID_HANDLE;
        }

        public static int FMOD_Studio_EventInstance_SetPaused(IntPtr _event, bool paused)
        {
            FmodInstance instance = InstanceOf(_event);
            if (instance == null) return ERR_INVALID_HANDLE;
            instance.SetPaused(paused);
            return OK;
        }

        public static int FMOD_Studio_EventInstance_Start(IntPtr _event)
        {
            FmodInstance instance = InstanceOf(_event);
            if (instance == null) return ERR_INVALID_HANDLE;
            if (Tracing) TraceStart(instance);
            instance.Start();
            return OK;
        }

        static int tracing = -1;
        internal static bool Tracing
        {
            get
            {
                if (tracing < 0) tracing = FmodConfig.EnvGet("TRACE") == "1" ? 1 : 0;
                return tracing == 1;
            }
        }

        static void TraceStart(FmodInstance instance)
        {
            var sb = new StringBuilder(160);
            sb.Append(Tag).Append("_EV f=").Append(Time.frameCount).Append(" start ").Append(instance.Event.Data.path);
            sb.Append(" vol=").Append(instance.Volume.ToString("0.###", System.Globalization.CultureInfo.InvariantCulture));
            int[] ps = instance.Event.Data.parameters;
            for (int i = 0; i < ps.Length; i++)
                sb.Append(' ').Append(FmodRuntime.Data.parameters[ps[i]].name).Append('=')
                  .Append(instance.Parameter(i).ToString("0.###", System.Globalization.CultureInfo.InvariantCulture));
            sb.Append(" playing=").Append(instance.Event.Playing.Count).Append(" voices=").Append(FmodRuntime.BusyVoices);
            Debug.Log(sb.ToString());
        }

        public static int FMOD_Studio_EventInstance_Stop(IntPtr _event, int mode)
        {
            FmodInstance instance = InstanceOf(_event);
            if (instance == null) return ERR_INVALID_HANDLE;
            instance.Stop(mode == 1);
            return OK;
        }

        public static int FMOD_Studio_EventInstance_GetTimelinePosition(IntPtr _event, out int position)
        {
            FmodInstance instance = InstanceOf(_event);
            position = instance != null ? instance.TimelineMilliseconds : 0;
            return instance != null ? OK : ERR_INVALID_HANDLE;
        }

        public static int FMOD_Studio_EventInstance_SetTimelinePosition(IntPtr _event, int position)
        {
            FmodInstance instance = InstanceOf(_event);
            if (instance == null) return ERR_INVALID_HANDLE;
            instance.Seek(position);
            return OK;
        }

        public static int FMOD_Studio_EventInstance_GetPlaybackState(IntPtr _event, IntPtr state)
        {
            FmodInstance instance = InstanceOf(_event);
            WriteInt(state, instance != null ? instance.State : FmodInstance.STOPPED);
            return instance != null ? OK : ERR_INVALID_HANDLE;
        }

        public static int FMOD_Studio_EventInstance_GetMinMaxDistance(IntPtr _event, out float min, out float max)
        {
            FmodInstance instance = InstanceOf(_event);
            min = instance == null ? 0f : instance.MinDistance >= 0 ? instance.MinDistance : instance.Event.Data.minDistance;
            max = instance == null ? 0f : instance.MaxDistance >= 0 ? instance.MaxDistance : instance.Event.Data.maxDistance;
            return instance != null ? OK : ERR_INVALID_HANDLE;
        }

        public static int FMOD_Studio_EventInstance_Release(IntPtr _event)
        {
            FmodInstance instance = InstanceOf(_event);
            if (instance == null) return ERR_INVALID_HANDLE;
            instance.Release();
            return OK;
        }

        public static int FMOD_Studio_EventInstance_IsVirtual(IntPtr _event, out bool virtualstate)
        {
            FmodInstance instance = InstanceOf(_event);
            virtualstate = instance != null && (instance.Standby || instance.FinalVolume <= 0.0005f);
            return instance != null ? OK : ERR_INVALID_HANDLE;
        }

        public static int FMOD_Studio_EventInstance_GetParameterByName(IntPtr _event, byte[] name, out float value, out float finalvalue)
        {
            return M_EventInstance_GetParameterByName(_event, Text(name), out value, out finalvalue);
        }

        public static int M_EventInstance_GetParameterByName(IntPtr _event, string name, out float value, out float finalvalue)
        {
            FmodInstance instance = InstanceOf(_event);
            value = finalvalue = 0f;
            if (instance == null) return ERR_INVALID_HANDLE;
            int slot = EventParameter(instance.Event, name ?? "");
            if (slot < 0) return ERR_EVENT_NOTFOUND;
            value = finalvalue = instance.Parameter(slot);
            return OK;
        }

        public static int FMOD_Studio_EventInstance_SetParameterByName(IntPtr _event, byte[] name, float value, bool ignoreseekspeed)
        {
            return M_EventInstance_SetParameterByName(_event, Text(name), value, ignoreseekspeed);
        }

        public static int M_EventInstance_SetParameterByName(IntPtr _event, string name, float value, bool ignoreseekspeed)
        {
            FmodInstance instance = InstanceOf(_event);
            if (instance == null) return ERR_INVALID_HANDLE;
            int slot = EventParameter(instance.Event, name ?? "");
            if (slot < 0) return ERR_EVENT_NOTFOUND;
            instance.SetParameter(slot, value);
            return OK;
        }

        public static int FMOD_Studio_EventInstance_SetParameterByNameWithLabel(IntPtr _event, byte[] name, byte[] label, bool ignoreseekspeed)
        {
            return M_EventInstance_SetParameterByNameWithLabel(_event, Text(name), Text(label), ignoreseekspeed);
        }

        public static int M_EventInstance_SetParameterByNameWithLabel(IntPtr _event, string name, string label, bool ignoreseekspeed)
        {
            FmodInstance instance = InstanceOf(_event);
            if (instance == null) return ERR_INVALID_HANDLE;
            int slot = EventParameter(instance.Event, name ?? "");
            if (slot < 0) return ERR_EVENT_NOTFOUND;
            instance.SetParameter(slot, LabelValue(instance.Event.Data.parameters[slot], label));
            return OK;
        }

        public static int FMOD_Studio_EventInstance_GetParameterByID(IntPtr _event, IntPtr id, out float value, out float finalvalue)
        {
            FmodInstance instance = InstanceOf(_event);
            value = finalvalue = 0f;
            if (instance == null) return ERR_INVALID_HANDLE;
            int slot = instance.SlotOf(ParameterIndex(id));
            if (slot < 0) return ERR_EVENT_NOTFOUND;
            value = finalvalue = instance.Parameter(slot);
            return OK;
        }

        public static int FMOD_Studio_EventInstance_SetParameterByID(IntPtr _event, IntPtr id, float value, bool ignoreseekspeed)
        {
            FmodInstance instance = InstanceOf(_event);
            if (instance == null) return ERR_INVALID_HANDLE;
            int index = ParameterIndex(id);
            int slot = instance.SlotOf(index);
            if (slot < 0) return index >= 0 && FmodRuntime.Data.parameters[index].global ? SetGlobal(index, value) : ERR_EVENT_NOTFOUND;
            instance.SetParameter(slot, value);
            return OK;
        }

        public static int FMOD_Studio_EventInstance_SetParameterByIDWithLabel(IntPtr _event, IntPtr id, byte[] label, bool ignoreseekspeed)
        {
            return M_EventInstance_SetParameterByIDWithLabel(_event, id, Text(label), ignoreseekspeed);
        }

        public static int M_EventInstance_SetParameterByIDWithLabel(IntPtr _event, IntPtr id, string label, bool ignoreseekspeed)
        {
            FmodInstance instance = InstanceOf(_event);
            if (instance == null) return ERR_INVALID_HANDLE;
            int index = ParameterIndex(id);
            int slot = instance.SlotOf(index);
            if (slot < 0) return ERR_EVENT_NOTFOUND;
            instance.SetParameter(slot, LabelValue(index, label));
            return OK;
        }

        public static int M_EventInstance_SetParametersByIDs(IntPtr _event, IntPtr ids, float[] values, int count, bool ignoreseekspeed)
        {
            FmodInstance instance = InstanceOf(_event);
            if (instance == null) return ERR_INVALID_HANDLE;
            if (ids == IntPtr.Zero || values == null) return ERR_INVALID_PARAM;
            FmodParameterId* arr = (FmodParameterId*)ids;
            int n = Math.Min(count, values.Length);
            for (int i = 0; i < n; i++)
            {
                FmodParameterId id = arr[i];
                int index = (int)id.data1 - 1;
                if (id.data2 != ParameterTag || index < 0 || index >= FmodRuntime.Data.parameters.Length) continue;
                int slot = instance.SlotOf(index);
                if (slot >= 0) instance.SetParameter(slot, values[i]);
                else if (FmodRuntime.Data.parameters[index].global) SetGlobal(index, values[i]);
            }
            return OK;
        }

        // FMOD 2.01 TriggerCue / FMOD 2.03 KeyOff.
        public static int FMOD_Studio_EventInstance_TriggerCue(IntPtr _event) { return InstanceOf(_event) != null ? OK : ERR_INVALID_HANDLE; }

        public static int FMOD_Studio_EventInstance_KeyOff(IntPtr _event) { return InstanceOf(_event) != null ? OK : ERR_INVALID_HANDLE; }

        public static int FMOD_Studio_EventInstance_SetCallback(IntPtr _event, IntPtr callback, uint callbackmask)
        {
            return M_EventInstance_SetCallback(_event, CallbackFromIntPtr(callback), callbackmask);
        }

        public static int M_EventInstance_SetCallback(IntPtr _event, FmodEventCallback callback, uint callbackmask)
        {
            FmodInstance instance = InstanceOf(_event);
            if (instance == null) return ERR_INVALID_HANDLE;
            instance.Callback = callback;
            instance.CallbackMask = callback != null ? callbackmask : 0u;
            return OK;
        }

        public static int FMOD_Studio_EventInstance_GetUserData(IntPtr _event, out IntPtr userdata)
        {
            FmodInstance instance = InstanceOf(_event);
            userdata = instance != null ? instance.UserData : IntPtr.Zero;
            return instance != null ? OK : ERR_INVALID_HANDLE;
        }

        public static int FMOD_Studio_EventInstance_SetUserData(IntPtr _event, IntPtr userdata)
        {
            FmodInstance instance = InstanceOf(_event);
            if (instance == null) return ERR_INVALID_HANDLE;
            instance.UserData = userdata;
            return OK;
        }

        // ------------------------------------------------------------ Studio::Bus

        public static bool FMOD_Studio_Bus_IsValid(IntPtr bus) { return BusOf(bus) != null; }

        public static int FMOD_Studio_Bus_GetID(IntPtr bus, IntPtr id)
        {
            FmodBus b = BusOf(bus);
            if (b == null) return ERR_INVALID_HANDLE;
            WriteGuid(id, b.Data.guid);
            return OK;
        }

        public static int FMOD_Studio_Bus_GetPath(IntPtr bus, IntPtr path, int size, out int retrieved)
        {
            FmodBus b = BusOf(bus);
            retrieved = 0;
            return b == null ? ERR_INVALID_HANDLE : WriteText(b.Data.path, path, size, out retrieved);
        }

        public static int M_Bus_GetPath(IntPtr bus, out string path)
        {
            FmodBus b = BusOf(bus);
            path = b != null ? b.Data.path : "";
            return b != null ? OK : ERR_INVALID_HANDLE;
        }

        public static int FMOD_Studio_Bus_GetVolume(IntPtr bus, out float volume, IntPtr zero)
        {
            float final;
            return FMOD_Studio_Bus_GetVolume(bus, out volume, out final);
        }

        public static int FMOD_Studio_Bus_GetVolume(IntPtr bus, out float volume, out float finalvolume)
        {
            FmodBus b = BusOf(bus);
            volume = b != null ? b.Fader : 0f;
            finalvolume = b != null ? b.Gain : 0f;
            return b != null ? OK : ERR_INVALID_HANDLE;
        }

        public static int FMOD_Studio_Bus_SetVolume(IntPtr bus, float volume)
        {
            FmodBus b = BusOf(bus);
            if (b == null) return ERR_INVALID_HANDLE;
            b.Fader = Mathf.Max(0f, volume);
            FmodRuntime.UpdateBuses();
            return OK;
        }

        public static int FMOD_Studio_Bus_GetPaused(IntPtr bus, out bool paused)
        {
            FmodBus b = BusOf(bus);
            paused = b != null && b.Paused;
            return b != null ? OK : ERR_INVALID_HANDLE;
        }

        public static int FMOD_Studio_Bus_SetPaused(IntPtr bus, bool paused)
        {
            FmodBus b = BusOf(bus);
            if (b == null) return ERR_INVALID_HANDLE;
            if (b.Paused == paused) return OK;
            b.Paused = paused;
            FmodRuntime.UpdateBuses();
            return OK;
        }

        public static int FMOD_Studio_Bus_GetMute(IntPtr bus, out bool mute)
        {
            FmodBus b = BusOf(bus);
            mute = b != null && b.Muted;
            return b != null ? OK : ERR_INVALID_HANDLE;
        }

        public static int FMOD_Studio_Bus_SetMute(IntPtr bus, bool mute)
        {
            FmodBus b = BusOf(bus);
            if (b == null) return ERR_INVALID_HANDLE;
            b.Muted = mute;
            FmodRuntime.UpdateBuses();
            return OK;
        }

        public static int FMOD_Studio_Bus_StopAllEvents(IntPtr bus, int mode)
        {
            FmodBus b = BusOf(bus);
            if (b == null) return ERR_INVALID_HANDLE;
            for (int i = 0; i < slots.Count; i++)
            {
                FmodInstance instance = slots[i];
                if (instance != null && instance.Parent == null && instance.Event.Bus != null && FmodRuntime.BusContains(b, instance.Event.Bus))
                    instance.Stop(mode == 1);
            }
            return OK;
        }

        public static int FMOD_Studio_Bus_LockChannelGroup(IntPtr bus)
        {
            return BusOf(bus) != null ? OK : ERR_INVALID_HANDLE;
        }

        public static int FMOD_Studio_Bus_UnlockChannelGroup(IntPtr bus)
        {
            return BusOf(bus) != null ? OK : ERR_INVALID_HANDLE;
        }

        public static int FMOD_Studio_Bus_GetChannelGroup(IntPtr bus, out IntPtr group)
        {
            FmodBus b = BusOf(bus);
            group = b != null ? Handle(KindChannelGroup, 0, b.Index) : IntPtr.Zero;
            return b != null ? OK : ERR_INVALID_HANDLE;
        }

        // ------------------------------------------------------------ Studio::VCA

        public static bool FMOD_Studio_VCA_IsValid(IntPtr vca) { return VcaOf(vca) >= 0; }

        public static int FMOD_Studio_VCA_GetID(IntPtr vca, IntPtr id)
        {
            int v = VcaOf(vca);
            if (v < 0) return ERR_INVALID_HANDLE;
            WriteGuid(id, FmodRuntime.Data.vcas[v].guid);
            return OK;
        }

        public static int FMOD_Studio_VCA_GetPath(IntPtr vca, IntPtr path, int size, out int retrieved)
        {
            int v = VcaOf(vca);
            retrieved = 0;
            return v < 0 ? ERR_INVALID_HANDLE : WriteText(FmodRuntime.Data.vcas[v].path, path, size, out retrieved);
        }

        public static int M_VCA_GetPath(IntPtr vca, out string path)
        {
            int v = VcaOf(vca);
            path = v >= 0 ? FmodRuntime.Data.vcas[v].path : "";
            return v >= 0 ? OK : ERR_INVALID_HANDLE;
        }

        public static int FMOD_Studio_VCA_GetVolume(IntPtr vca, out float volume, IntPtr zero)
        {
            float final;
            return FMOD_Studio_VCA_GetVolume(vca, out volume, out final);
        }

        public static int FMOD_Studio_VCA_GetVolume(IntPtr vca, out float volume, out float finalvolume)
        {
            int v = VcaOf(vca);
            volume = finalvolume = v >= 0 ? FmodRuntime.VcaVolumes[v] : 0f;
            return v >= 0 ? OK : ERR_INVALID_HANDLE;
        }

        public static int FMOD_Studio_VCA_SetVolume(IntPtr vca, float volume)
        {
            int v = VcaOf(vca);
            if (v < 0) return ERR_INVALID_HANDLE;
            FmodRuntime.VcaVolumes[v] = Mathf.Max(0f, volume);
            FmodRuntime.UpdateBuses();
            return OK;
        }

        // ------------------------------------------------------------ Studio::Bank

        public static bool FMOD_Studio_Bank_IsValid(IntPtr bank) { return BankOf(bank) >= 0; }

        public static int FMOD_Studio_Bank_GetID(IntPtr bank, IntPtr id)
        {
            if (BankOf(bank) < 0) return ERR_INVALID_HANDLE;
            WriteGuid(id, null);
            return OK;
        }

        public static int FMOD_Studio_Bank_GetPath(IntPtr bank, IntPtr path, int size, out int retrieved)
        {
            int b = BankOf(bank);
            retrieved = 0;
            return b < 0 ? ERR_INVALID_HANDLE : WriteText("bank:/" + BankName(b), path, size, out retrieved);
        }

        public static int M_Bank_GetPath(IntPtr bank, out string path)
        {
            int b = BankOf(bank);
            path = b >= 0 ? ("bank:/" + BankName(b)) : "";
            return b >= 0 ? OK : ERR_INVALID_HANDLE;
        }

        public static int FMOD_Studio_Bank_Unload(IntPtr bank)
        {
            int b = BankOf(bank);
            if (b < 0) return ERR_INVALID_HANDLE;
            bankLoaded[b] = false;
            return OK;
        }

        public static int FMOD_Studio_Bank_LoadSampleData(IntPtr bank) { return BankOf(bank) >= 0 ? OK : ERR_INVALID_HANDLE; }

        public static int FMOD_Studio_Bank_UnloadSampleData(IntPtr bank) { return BankOf(bank) >= 0 ? OK : ERR_INVALID_HANDLE; }

        public static int FMOD_Studio_Bank_GetLoadingState(IntPtr bank, IntPtr state)
        {
            int b = BankOf(bank);
            WriteInt(state, b >= 0 ? 3 : 1);
            return b >= 0 ? OK : ERR_INVALID_HANDLE;
        }

        public static int FMOD_Studio_Bank_GetSampleLoadingState(IntPtr bank, IntPtr state)
        {
            int b = BankOf(bank);
            WriteInt(state, b >= 0 ? 3 : 1);
            return b >= 0 ? OK : ERR_INVALID_HANDLE;
        }

        public static int FMOD_Studio_Bank_GetEventCount(IntPtr bank, out int count)
        {
            int b = BankOf(bank);
            count = 0;
            if (b < 0) return ERR_INVALID_HANDLE;
            foreach (FmodEvent ev in FmodRuntime.Events)
                if (ev.Data.path.Length > 0 && Array.IndexOf(ev.Data.banks, b) >= 0) count++;
            return OK;
        }

        public static int FMOD_Studio_Bank_GetEventList(IntPtr bank, IntPtr[] array, int capacity, out int count)
        {
            int b = BankOf(bank);
            count = 0;
            if (b < 0) return ERR_INVALID_HANDLE;
            foreach (FmodEvent ev in FmodRuntime.Events)
            {
                if (array == null || count >= capacity || count >= array.Length) break;
                if (ev.Data.path.Length > 0 && Array.IndexOf(ev.Data.banks, b) >= 0) array[count++] = DescriptionHandle(ev);
            }
            return OK;
        }

        public static int FMOD_Studio_Bank_GetStringCount(IntPtr bank, out int count)
        {
            count = 0;
            return BankOf(bank) >= 0 ? OK : ERR_INVALID_HANDLE;
        }

        // ------------------------------------------------------------ Core System / ChannelGroup / FFT DSP

        static int ClampFftWindowSize(int size)
        {
            if (size < 16) return 16;
            if (size > 16384) return 16384;
            int p = 16;
            while (p < size && p < 16384) p <<= 1;
            return p;
        }

        static void EnsureFftBuffers(FmodDspSlot slot)
        {
            int want = slot.WindowSize;
            if (slot.SpectrumBuf == null || slot.SpectrumBuf.Length != want)
            {
                if (slot.SpectrumPinned)
                {
                    slot.SpectrumPin.Free();
                    slot.SpectrumPinned = false;
                }
                slot.SpectrumBuf = new float[want];
                slot.SpectrumPin = GCHandle.Alloc(slot.SpectrumBuf, GCHandleType.Pinned);
                slot.SpectrumPinned = true;
            }
            int structBytes = 8 + FftMaxChannels * IntPtr.Size;
            if (slot.FftStructPtr == IntPtr.Zero)
                slot.FftStructPtr = Marshal.AllocHGlobal(structBytes);
            IntPtr bufPtr = slot.SpectrumPin.AddrOfPinnedObject();
            Marshal.WriteInt32(slot.FftStructPtr, 0, want);
            Marshal.WriteInt32(slot.FftStructPtr, 4, 2);
            Marshal.WriteIntPtr(slot.FftStructPtr, 8, bufPtr);
            Marshal.WriteIntPtr(slot.FftStructPtr, 8 + IntPtr.Size, bufPtr);
            for (int ch = 2; ch < FftMaxChannels; ch++)
                Marshal.WriteIntPtr(slot.FftStructPtr, 8 + ch * IntPtr.Size, IntPtr.Zero);
        }

        static void FreeDspResources(FmodDspSlot slot)
        {
            if (slot.SpectrumPinned)
            {
                slot.SpectrumPin.Free();
                slot.SpectrumPinned = false;
            }
            slot.SpectrumBuf = null;
            if (slot.FftStructPtr != IntPtr.Zero)
            {
                Marshal.FreeHGlobal(slot.FftStructPtr);
                slot.FftStructPtr = IntPtr.Zero;
            }
        }

        static void DetachDspFromBus(FmodDspSlot slot)
        {
            if (slot.AttachedBusIndex < 0) return;
            int busIdx = slot.AttachedBusIndex;
            bool releaseTap = slot.TapAcquired;
            slot.AttachedBusIndex = -1;
            slot.TapAcquired = false;
            List<int> list;
            if (busAttachedDsps.TryGetValue(busIdx, out list))
                list.Remove(slot.Slot);
            if (releaseTap && busIdx < FmodRuntime.Buses.Length)
                FmodRuntime.ReleaseBusTap(FmodRuntime.Buses[busIdx], slot.AtInput);
        }

        public static int FMOD5_System_GetMasterChannelGroup(IntPtr system, out IntPtr channelgroup)
        {
            Initialize();
            channelgroup = Handle(KindChannelGroup, 0, 0);
            return OK;
        }

        public static int FMOD5_System_GetChannelsPlaying(IntPtr system, out int channels, out int realchannels)
        {
            channels = realchannels = FmodRuntime.BusyVoices;
            return OK;
        }

        public static int FMOD5_System_GetChannelsPlaying(IntPtr system, out int channels, IntPtr realchannels)
        {
            channels = FmodRuntime.BusyVoices;
            if (realchannels != IntPtr.Zero) Marshal.WriteInt32(realchannels, channels);
            return OK;
        }

        public static int FMOD5_System_CreateDSPByType(IntPtr system, int type, out IntPtr dsp)
        {
            Initialize();
            int slotIdx;
            if (freeDspSlots.Count > 0) slotIdx = freeDspSlots.Pop();
            else
            {
                slotIdx = dspSlots.Count;
                dspSlots.Add(null);
                dspGenerations.Add(1);
            }
            if (slotIdx > 0xFFFF)
            {
                dsp = IntPtr.Zero;
                return ERR_MEMORY;
            }
            var slot = new FmodDspSlot
            {
                Slot = slotIdx,
                Generation = dspGenerations[slotIdx],
                DspType = type,
                IsFft = type == DspTypeFft,
            };
            dspSlots[slotIdx] = slot;
            dsp = Handle(KindDsp, slot.Generation, slotIdx);
            return OK;
        }

        public static int FMOD5_ChannelGroup_AddDSP(IntPtr channelgroup, int index, IntPtr dsp)
        {
            int busIdx = ChannelGroupBusIndexOf(channelgroup);
            if (busIdx < 0) return ERR_INVALID_HANDLE;
            FmodDspSlot slot = DspOf(dsp);
            if (slot == null) return ERR_INVALID_HANDLE;
            if (slot.AttachedBusIndex == busIdx) return OK;
            DetachDspFromBus(slot);
            List<int> list;
            if (!busAttachedDsps.TryGetValue(busIdx, out list))
            {
                list = new List<int>();
                busAttachedDsps[busIdx] = list;
            }
            if (index >= 0 && index <= list.Count) list.Insert(index, slot.Slot);
            else list.Add(slot.Slot);
            slot.AttachedBusIndex = busIdx;
            slot.AtInput = index == -3;  // CHANNELCONTROL_DSP_INDEX.TAIL precedes the channel group effects.
            slot.TapAcquired = slot.IsFft && busIdx < FmodRuntime.Buses.Length &&
                               FmodRuntime.AcquireBusTap(FmodRuntime.Buses[busIdx], slot.AtInput);
            return OK;
        }

        public static int FMOD5_ChannelGroup_RemoveDSP(IntPtr channelgroup, IntPtr dsp)
        {
            int busIdx = ChannelGroupBusIndexOf(channelgroup);
            if (busIdx < 0) return ERR_INVALID_HANDLE;
            FmodDspSlot slot = DspOf(dsp);
            if (slot == null) return ERR_INVALID_HANDLE;
            if (slot.AttachedBusIndex != busIdx) return ERR_INVALID_PARAM;
            DetachDspFromBus(slot);
            return OK;
        }

        public static int FMOD5_ChannelGroup_GetDSPIndex(IntPtr channelgroup, IntPtr dsp, out int index)
        {
            index = -1;
            int busIdx = ChannelGroupBusIndexOf(channelgroup);
            if (busIdx < 0) return ERR_INVALID_HANDLE;
            FmodDspSlot slot = DspOf(dsp);
            if (slot == null) return ERR_INVALID_HANDLE;
            List<int> list;
            if (busAttachedDsps.TryGetValue(busIdx, out list))
            {
                index = list.IndexOf(slot.Slot);
                if (index >= 0) return OK;
            }
            return ERR_INVALID_PARAM;
        }

        public static int FMOD5_ChannelGroup_GetDSP(IntPtr channelgroup, int index, out IntPtr dsp)
        {
            dsp = IntPtr.Zero;
            int busIdx = ChannelGroupBusIndexOf(channelgroup);
            if (busIdx < 0) return ERR_INVALID_HANDLE;
            List<int> list;
            if (busAttachedDsps.TryGetValue(busIdx, out list) && index >= 0 && index < list.Count)
            {
                FmodDspSlot slot = dspSlots[list[index]];
                if (slot != null)
                {
                    dsp = Handle(KindDsp, slot.Generation, slot.Slot);
                    return OK;
                }
            }
            return ERR_INVALID_PARAM;
        }

        public static int FMOD5_ChannelGroup_GetNumDSPs(IntPtr channelgroup, out int numdsps)
        {
            numdsps = 0;
            int busIdx = ChannelGroupBusIndexOf(channelgroup);
            if (busIdx < 0) return ERR_INVALID_HANDLE;
            List<int> list;
            if (busAttachedDsps.TryGetValue(busIdx, out list)) numdsps = list.Count;
            return OK;
        }

        public static int FMOD5_DSP_SetParameterInt(IntPtr dsp, int index, int value)
        {
            FmodDspSlot slot = DspOf(dsp);
            if (slot == null) return ERR_INVALID_HANDLE;
            if (slot.IsFft)
            {
                if (index == 0) slot.WindowSize = ClampFftWindowSize(value);
                else if (index == 1) slot.WindowType = value >= 0 && value <= 5 ? value : 3;
            }
            return OK;
        }

        public static int FMOD5_DSP_GetParameterInt(IntPtr dsp, int index, out int value, IntPtr valuestr, int valuestrlen)
        {
            value = 0;
            FmodDspSlot slot = DspOf(dsp);
            if (slot == null) return ERR_INVALID_HANDLE;
            if (slot.IsFft)
            {
                if (index == 0) value = slot.WindowSize;
                else if (index == 1) value = slot.WindowType;
            }
            return OK;
        }

        public static int FMOD5_DSP_GetParameterData(IntPtr dsp, int index, out IntPtr data, out uint length, IntPtr valuestr, int valuestrlen)
        {
            return M_DSP_GetParameterData(dsp, index, out data, out length);
        }

        public static int M_DSP_GetParameterData(IntPtr dsp, int index, out IntPtr data, out uint length)
        {
            data = IntPtr.Zero;
            length = 0u;
            FmodDspSlot slot = DspOf(dsp);
            if (slot == null) return ERR_INVALID_HANDLE;
            if (!slot.IsFft || index != 2) return ERR_INVALID_PARAM;
            EnsureFftBuffers(slot);
            FmodBus bus = slot.AttachedBusIndex >= 0 && slot.AttachedBusIndex < FmodRuntime.Buses.Length
                ? FmodRuntime.Buses[slot.AttachedBusIndex]
                : null;
            FmodRuntime.ReadBusSpectrum(bus, slot.SpectrumBuf, slot.WindowType, slot.AtInput);
            data = slot.FftStructPtr;
            length = (uint)(8 + FftMaxChannels * IntPtr.Size);
            return OK;
        }

        public static int FMOD5_DSP_Release(IntPtr dsp)
        {
            FmodDspSlot slot = DspOf(dsp);
            if (slot == null) return ERR_INVALID_HANDLE;
            DetachDspFromBus(slot);
            FreeDspResources(slot);
            dspGenerations[slot.Slot]++;
            dspSlots[slot.Slot] = null;
            freeDspSlots.Push(slot.Slot);
            return OK;
        }

        // TEST-ONLY: triggers an FMOD event by events.json index (used by real-FMOD parity tests).
        public static void PlayOneShotIndex(int index)
        {
            if (!initialized || index < 0 || index >= FmodRuntime.Events.Length) return;
            FmodInstance inst = Allocate(FmodRuntime.Events[index]);
            if (inst == null) return;
            inst.Start();
            inst.Release();
        }
    }
}

// Clean-room zero-reflection JSON parser for Radical's FMOD events.json (C# 5).
// Eliminates UnityEngine.JsonUtility dependency so FmodRuntime works on dn2cpp AOT
// without runtime reflection and tolerates partial or missing optional arrays safely.
//
// Copyright (c) 2026 xob0t (MIT License).

using System;
using System.Collections.Generic;
using System.Globalization;
using System.Text;

namespace Radical.Fmod
{
    [Serializable] public class FmodData
    {
        public string[] banks;
        public FmodEventData[] events;
        public FmodSnapshotData[] snapshots;
        public FmodBusData[] buses;
        public FmodVcaData[] vcas;
        public FmodParameterData[] parameters;
        public FmodInstrumentData[] instruments;
        public FmodClipData[] clips;
    }

    [Serializable] public class FmodClipData
    {
        public string path;
        public string bank;
        public string bankFile;
        public int subsound;
        public string name;
        public int samples;
        public int rate;
        public int channels;
        public bool stream;
    }

    [Serializable] public class FmodDynamicsData
    {
        public int kind; // 0 compressor, 1 limiter
        public int order; // its place in the bus's effect chain
        public bool preFader;
        public bool bypass;
        public float threshold;
        public float ratio;
        public float attack;
        public float release;
        public float makeup;
        public float ceiling;
        public bool linked;
        public bool useSidechain;
        public int sidechainBus = -1;
    }

    // A bus an instance plays some of its placements through: a track's compressors and limiters, and the sends on
    // the placements' tracks.
    [Serializable] public class FmodTrackDynamicsData
    {
        public FmodDynamicsData[] dynamics;
        // Sends, SendStride floats each: [target mixer bus, level dB relative to the placement's own level].
        public float[] sends;
        public const int SendStride = 2;
    }

    [Serializable] public class FmodBusData
    {
        public string path;
        public int[] guid;
        public int parent;
        public float volume;
        public int fader; // how many of its effects come before its fader
        public FmodDynamicsData[] dynamics;
        // SFX reverbs, ReverbStride floats each: [order, bypass, FMOD's 13 SFX reverb parameters].
        public float[] reverbs;
        // Sends, SendStride floats each: [order, target bus, level dB].
        public float[] sends;
        public bool sidechainSender;
        public const int ReverbStride = 15, SendStride = 3;
    }

    [Serializable] public class FmodVcaData { public string path; public int[] guid; public float volume; public int[] buses; }

    [Serializable] public class FmodParameterData
    {
        public string name;
        public int[] guid;
        public float minimum;
        public float maximum;
        public float defaultValue;
        public bool global;
        public bool discrete;
        public bool labeled;
        public bool distance;
        public string[] labels;
    }

    [Serializable] public class FmodSnapshotData
    {
        public string path;
        public int priority;
        public float intensity;
        public int[] buses;
        public int[] properties;
        public float[] values;
    }

    [Serializable] public class FmodInstrumentData
    {
        public int kind; // 0 single, 1 multi, 2 scatterer, 3 event, 4 snapshot, 5 command
        public int clip;
        public int[] children;
        public float[] weights;
        public bool shuffle;
        public int loopCount;
        public float volume;
        public float pitch;
        public float volumeRandom;
        public float pitchRandom;
        public float startOffset;
        public float startOffsetRandom;
        public int trim;
        public float attack;
        public float release;
        public float probability;
        public float delayMin;
        public float delayMax;
        public int maxVoices;
        public int @event;
        public int snapshot;
        public float intensity;
        public float intervalMin;
        public float intervalMax;
        public float spawnRate;
        public int spawnCount;
    }

    [Serializable] public class FmodPlacementData
    {
        public int instrument;
        public int start;
        public int length;
        public bool async;
        public bool sheet;
        public float volume;
        public int trackDynamics = -1;
        public int[] automation;
        public int[] parameters;
        public float[] minimum;
        public float[] maximum;
    }

    [Serializable] public class FmodMarkerData { public string name; public int position; public bool region; }

    [Serializable] public class FmodTransitionData
    {
        public int start;
        public int end;
        public int destination;
        public int[] parameters;
        public float[] minimum;
        public float[] maximum;
        public bool stopping;
        public int quantization;
        public int quantizationCount;
        public float chance;
        public int fadeOut;
        public int fadeIn;
    }

    [Serializable] public class FmodTempoData { public int position; public float bpm; public int upper; public int lower; }

    [Serializable] public class FmodAutomationData { public int property; public int parameter; public float[] x; public float[] y; public bool[] step; }

    [Serializable] public class FmodEventData
    {
        public string path;
        public int[] guid;
        public int[] banks;
        public int bus;
        public float volume;
        public float pitch;
        public float volumeRandom;
        public float pitchRandom;
        public float attack;
        public float release;
        public bool is3D;
        public int rolloff;
        public float minDistance;
        public float maxDistance;
        public int maxInstances;
        public float cooldown;
        public int priority;
        public bool oneshot;
        public int length;
        public int snapshot;
        public int[] parameters;
        public FmodPlacementData[] placements;
        public FmodMarkerData[] markers;
        public FmodTransitionData[] transitions;
        public FmodTempoData[] tempos;
        public FmodAutomationData[] automation;
        public FmodDynamicsData[] dynamics;
        // The master track's sends, FmodTrackDynamicsData.SendStride floats each: [target mixer bus, level dB relative
        // to the instance's level].
        public float[] sends;
        public FmodTrackDynamicsData[] trackDynamics;
    }

    public static class FmodJson
    {
        public static FmodData Deserialize(string json)
        {
            if (string.IsNullOrEmpty(json)) return EmptyData();
            var r = new Reader(json);
            r.SkipWs();
            if (r.AtEnd) return EmptyData();
            if (r.TryNull())
            {
                r.SkipWs();
                if (!r.AtEnd) throw new FormatException("Trailing content after null in FMOD events.json");
                return EmptyData();
            }
            FmodData data = ReadFmodData(ref r);
            r.SkipWs();
            if (!r.AtEnd) throw new FormatException("Trailing content after FMOD events.json");
            return Normalize(data);
        }

        public static FmodData EmptyData()
        {
            return new FmodData
            {
                banks = new string[0],
                events = new FmodEventData[0],
                snapshots = new FmodSnapshotData[0],
                buses = new FmodBusData[0],
                vcas = new FmodVcaData[0],
                parameters = new FmodParameterData[0],
                instruments = new FmodInstrumentData[0],
                clips = new FmodClipData[0],
            };
        }

        public static FmodData Normalize(FmodData d)
        {
            if (d == null) return EmptyData();
            if (d.banks == null) d.banks = new string[0];
            if (d.events == null) d.events = new FmodEventData[0];
            if (d.snapshots == null) d.snapshots = new FmodSnapshotData[0];
            if (d.buses == null) d.buses = new FmodBusData[0];
            if (d.vcas == null) d.vcas = new FmodVcaData[0];
            if (d.parameters == null) d.parameters = new FmodParameterData[0];
            if (d.instruments == null) d.instruments = new FmodInstrumentData[0];
            if (d.clips == null) d.clips = new FmodClipData[0];

            for (int i = 0; i < d.events.Length; i++)
            {
                FmodEventData e = d.events[i] ?? (d.events[i] = new FmodEventData());
                if (e.path == null) e.path = "";
                if (e.guid == null) e.guid = new int[4];
                if (e.banks == null) e.banks = new int[0];
                if (e.parameters == null) e.parameters = new int[0];
                if (e.placements == null) e.placements = new FmodPlacementData[0];
                for (int j = 0; j < e.placements.Length; j++)
                {
                    FmodPlacementData pl = e.placements[j] ?? (e.placements[j] = new FmodPlacementData());
                    if (pl.automation == null) pl.automation = new int[0];
                    if (pl.parameters == null) pl.parameters = new int[0];
                    if (pl.minimum == null) pl.minimum = new float[0];
                    if (pl.maximum == null) pl.maximum = new float[0];
                }
                if (e.markers == null) e.markers = new FmodMarkerData[0];
                for (int j = 0; j < e.markers.Length; j++)
                {
                    FmodMarkerData mk = e.markers[j] ?? (e.markers[j] = new FmodMarkerData());
                    if (mk.name == null) mk.name = "";
                }
                if (e.transitions == null) e.transitions = new FmodTransitionData[0];
                for (int j = 0; j < e.transitions.Length; j++)
                {
                    FmodTransitionData tr = e.transitions[j] ?? (e.transitions[j] = new FmodTransitionData());
                    if (tr.parameters == null) tr.parameters = new int[0];
                    if (tr.minimum == null) tr.minimum = new float[0];
                    if (tr.maximum == null) tr.maximum = new float[0];
                }
                if (e.tempos == null) e.tempos = new FmodTempoData[0];
                for (int j = 0; j < e.tempos.Length; j++)
                {
                    if (e.tempos[j] == null) e.tempos[j] = new FmodTempoData();
                }
                if (e.automation == null) e.automation = new FmodAutomationData[0];
                for (int j = 0; j < e.automation.Length; j++)
                {
                    FmodAutomationData au = e.automation[j] ?? (e.automation[j] = new FmodAutomationData());
                    if (au.x == null) au.x = new float[0];
                    if (au.y == null) au.y = new float[0];
                    if (au.step == null) au.step = new bool[0];
                }
                if (e.dynamics == null) e.dynamics = new FmodDynamicsData[0];
                for (int j = 0; j < e.dynamics.Length; j++)
                    if (e.dynamics[j] == null) e.dynamics[j] = new FmodDynamicsData();
                if (e.sends == null || e.sends.Length % FmodTrackDynamicsData.SendStride != 0) e.sends = new float[0];
                if (e.trackDynamics == null) e.trackDynamics = new FmodTrackDynamicsData[0];
                for (int j = 0; j < e.trackDynamics.Length; j++)
                {
                    FmodTrackDynamicsData td = e.trackDynamics[j] ?? (e.trackDynamics[j] = new FmodTrackDynamicsData());
                    if (td.dynamics == null) td.dynamics = new FmodDynamicsData[0];
                    if (td.sends == null || td.sends.Length % FmodTrackDynamicsData.SendStride != 0) td.sends = new float[0];
                    for (int k = 0; k < td.dynamics.Length; k++)
                        if (td.dynamics[k] == null) td.dynamics[k] = new FmodDynamicsData();
                }
            }
            for (int i = 0; i < d.instruments.Length; i++)
            {
                FmodInstrumentData inst = d.instruments[i] ?? (d.instruments[i] = new FmodInstrumentData());
                if (inst.children == null) inst.children = new int[0];
                if (inst.weights == null) inst.weights = new float[0];
            }
            for (int i = 0; i < d.buses.Length; i++)
            {
                FmodBusData b = d.buses[i] ?? (d.buses[i] = new FmodBusData());
                if (b.path == null) b.path = "";
                if (b.guid == null) b.guid = new int[4];
                if (b.dynamics == null) b.dynamics = new FmodDynamicsData[0];
                for (int j = 0; j < b.dynamics.Length; j++)
                    if (b.dynamics[j] == null) b.dynamics[j] = new FmodDynamicsData();
                if (b.reverbs == null || b.reverbs.Length % FmodBusData.ReverbStride != 0) b.reverbs = new float[0];
                if (b.sends == null || b.sends.Length % FmodBusData.SendStride != 0) b.sends = new float[0];
            }
            for (int i = 0; i < d.vcas.Length; i++)
            {
                FmodVcaData v = d.vcas[i] ?? (d.vcas[i] = new FmodVcaData());
                if (v.path == null) v.path = "";
                if (v.guid == null) v.guid = new int[4];
                if (v.buses == null) v.buses = new int[0];
            }
            for (int i = 0; i < d.parameters.Length; i++)
            {
                FmodParameterData p = d.parameters[i] ?? (d.parameters[i] = new FmodParameterData());
                if (p.name == null) p.name = "";
                if (p.guid == null) p.guid = new int[4];
                if (p.labels == null) p.labels = new string[0];
            }
            for (int i = 0; i < d.snapshots.Length; i++)
            {
                FmodSnapshotData s = d.snapshots[i] ?? (d.snapshots[i] = new FmodSnapshotData());
                if (s.path == null) s.path = "";
                if (s.buses == null) s.buses = new int[0];
                if (s.properties == null) s.properties = new int[0];
                if (s.values == null) s.values = new float[0];
            }
            for (int i = 0; i < d.clips.Length; i++)
            {
                FmodClipData c = d.clips[i] ?? (d.clips[i] = new FmodClipData());
                if (c.path == null) c.path = "";
                if (c.bank == null) c.bank = "";
                if (c.bankFile == null) c.bankFile = "";
                if (c.name == null) c.name = "";
            }
            return d;
        }

        // ---------------------------------------------------------------- DTO readers

        static FmodData ReadFmodData(ref Reader r)
        {
            var d = new FmodData();
            r.Expect('{');
            bool first = true;
            while (!r.TryClose('}'))
            {
                if (!first) r.Expect(',');
                first = false;
                string key = r.ReadString();
                r.Expect(':');
                switch (key)
                {
                    case "banks": d.banks = ReadStringArray(ref r); break;
                    case "events": d.events = ReadEventArray(ref r); break;
                    case "snapshots": d.snapshots = ReadSnapshotArray(ref r); break;
                    case "buses": d.buses = ReadBusArray(ref r); break;
                    case "vcas": d.vcas = ReadVcaArray(ref r); break;
                    case "parameters": d.parameters = ReadParameterArray(ref r); break;
                    case "instruments": d.instruments = ReadInstrumentArray(ref r); break;
                    case "clips": d.clips = ReadClipArray(ref r); break;
                    default: r.SkipValue(); break;
                }
            }
            return d;
        }

        static FmodClipData[] ReadClipArray(ref Reader r)
        {
            if (r.TryNull()) return new FmodClipData[0];
            var list = new List<FmodClipData>();
            r.Expect('[');
            bool first = true;
            while (!r.TryClose(']'))
            {
                if (!first) r.Expect(',');
                first = false;
                list.Add(ReadClip(ref r));
            }
            return list.ToArray();
        }

        static FmodClipData ReadClip(ref Reader r)
        {
            if (r.TryNull()) return new FmodClipData();
            var c = new FmodClipData();
            r.Expect('{');
            bool first = true;
            while (!r.TryClose('}'))
            {
                if (!first) r.Expect(',');
                first = false;
                string key = r.ReadString();
                r.Expect(':');
                switch (key)
                {
                    case "path": c.path = r.ReadStringOrNull(); break;
                    case "bank": c.bank = r.ReadStringOrNull(); break;
                    case "bankFile": c.bankFile = r.ReadStringOrNull(); break;
                    case "subsound": c.subsound = r.ReadInt(); break;
                    case "name": c.name = r.ReadStringOrNull(); break;
                    case "samples": c.samples = r.ReadInt(); break;
                    case "rate": c.rate = r.ReadInt(); break;
                    case "channels": c.channels = r.ReadInt(); break;
                    case "stream": c.stream = r.ReadBool(); break;
                    default: r.SkipValue(); break;
                }
            }
            return c;
        }

        static FmodBusData[] ReadBusArray(ref Reader r)
        {
            if (r.TryNull()) return new FmodBusData[0];
            var list = new List<FmodBusData>();
            r.Expect('[');
            bool first = true;
            while (!r.TryClose(']'))
            {
                if (!first) r.Expect(',');
                first = false;
                list.Add(ReadBus(ref r));
            }
            return list.ToArray();
        }

        static FmodBusData ReadBus(ref Reader r)
        {
            if (r.TryNull()) return new FmodBusData();
            var b = new FmodBusData();
            r.Expect('{');
            bool first = true;
            while (!r.TryClose('}'))
            {
                if (!first) r.Expect(',');
                first = false;
                string key = r.ReadString();
                r.Expect(':');
                switch (key)
                {
                    case "path": b.path = r.ReadStringOrNull(); break;
                    case "guid": b.guid = ReadIntArray(ref r); break;
                    case "parent": b.parent = r.ReadInt(); break;
                    case "volume": b.volume = r.ReadFloat(); break;
                    case "fader": b.fader = r.ReadInt(); break;
                    case "dynamics": b.dynamics = ReadDynamicsArray(ref r); break;
                    case "reverbs": b.reverbs = ReadFloatArray(ref r); break;
                    case "sends": b.sends = ReadFloatArray(ref r); break;
                    case "sidechainSender": b.sidechainSender = r.ReadBool(); break;
                    default: r.SkipValue(); break;
                }
            }
            return b;
        }

        static FmodDynamicsData[] ReadDynamicsArray(ref Reader r)
        {
            if (r.TryNull()) return new FmodDynamicsData[0];
            var list = new List<FmodDynamicsData>();
            r.Expect('[');
            bool first = true;
            while (!r.TryClose(']'))
            {
                if (!first) r.Expect(',');
                first = false;
                list.Add(ReadDynamics(ref r));
            }
            return list.ToArray();
        }

        static FmodDynamicsData ReadDynamics(ref Reader r)
        {
            if (r.TryNull()) return new FmodDynamicsData();
            var d = new FmodDynamicsData();
            r.Expect('{');
            bool first = true;
            while (!r.TryClose('}'))
            {
                if (!first) r.Expect(',');
                first = false;
                string key = r.ReadString();
                r.Expect(':');
                switch (key)
                {
                    case "kind": d.kind = r.ReadInt(); break;
                    case "order": d.order = r.ReadInt(); break;
                    case "preFader": d.preFader = r.ReadBool(); break;
                    case "bypass": d.bypass = r.ReadBool(); break;
                    case "threshold": d.threshold = r.ReadFloat(); break;
                    case "ratio": d.ratio = r.ReadFloat(); break;
                    case "attack": d.attack = r.ReadFloat(); break;
                    case "release": d.release = r.ReadFloat(); break;
                    case "makeup": d.makeup = r.ReadFloat(); break;
                    case "ceiling": d.ceiling = r.ReadFloat(); break;
                    case "linked": d.linked = r.ReadBool(); break;
                    case "useSidechain": d.useSidechain = r.ReadBool(); break;
                    case "sidechainBus": d.sidechainBus = r.ReadInt(); break;
                    default: r.SkipValue(); break;
                }
            }
            return d;
        }

        static FmodTrackDynamicsData[] ReadTrackDynamicsArray(ref Reader r)
        {
            if (r.TryNull()) return new FmodTrackDynamicsData[0];
            var list = new List<FmodTrackDynamicsData>();
            r.Expect('[');
            bool first = true;
            while (!r.TryClose(']'))
            {
                if (!first) r.Expect(',');
                first = false;
                list.Add(ReadTrackDynamics(ref r));
            }
            return list.ToArray();
        }

        static FmodTrackDynamicsData ReadTrackDynamics(ref Reader r)
        {
            if (r.TryNull()) return new FmodTrackDynamicsData();
            var td = new FmodTrackDynamicsData();
            r.Expect('{');
            bool first = true;
            while (!r.TryClose('}'))
            {
                if (!first) r.Expect(',');
                first = false;
                string key = r.ReadString();
                r.Expect(':');
                switch (key)
                {
                    case "dynamics": td.dynamics = ReadDynamicsArray(ref r); break;
                    case "sends": td.sends = ReadFloatArray(ref r); break;
                    default: r.SkipValue(); break;
                }
            }
            return td;
        }

        static FmodVcaData[] ReadVcaArray(ref Reader r)
        {
            if (r.TryNull()) return new FmodVcaData[0];
            var list = new List<FmodVcaData>();
            r.Expect('[');
            bool first = true;
            while (!r.TryClose(']'))
            {
                if (!first) r.Expect(',');
                first = false;
                list.Add(ReadVca(ref r));
            }
            return list.ToArray();
        }

        static FmodVcaData ReadVca(ref Reader r)
        {
            if (r.TryNull()) return new FmodVcaData();
            var v = new FmodVcaData();
            r.Expect('{');
            bool first = true;
            while (!r.TryClose('}'))
            {
                if (!first) r.Expect(',');
                first = false;
                string key = r.ReadString();
                r.Expect(':');
                switch (key)
                {
                    case "path": v.path = r.ReadStringOrNull(); break;
                    case "guid": v.guid = ReadIntArray(ref r); break;
                    case "volume": v.volume = r.ReadFloat(); break;
                    case "buses": v.buses = ReadIntArray(ref r); break;
                    default: r.SkipValue(); break;
                }
            }
            return v;
        }

        static FmodParameterData[] ReadParameterArray(ref Reader r)
        {
            if (r.TryNull()) return new FmodParameterData[0];
            var list = new List<FmodParameterData>();
            r.Expect('[');
            bool first = true;
            while (!r.TryClose(']'))
            {
                if (!first) r.Expect(',');
                first = false;
                list.Add(ReadParameter(ref r));
            }
            return list.ToArray();
        }

        static FmodParameterData ReadParameter(ref Reader r)
        {
            if (r.TryNull()) return new FmodParameterData();
            var p = new FmodParameterData();
            r.Expect('{');
            bool first = true;
            while (!r.TryClose('}'))
            {
                if (!first) r.Expect(',');
                first = false;
                string key = r.ReadString();
                r.Expect(':');
                switch (key)
                {
                    case "name": p.name = r.ReadStringOrNull(); break;
                    case "guid": p.guid = ReadIntArray(ref r); break;
                    case "minimum": p.minimum = r.ReadFloat(); break;
                    case "maximum": p.maximum = r.ReadFloat(); break;
                    case "defaultValue": p.defaultValue = r.ReadFloat(); break;
                    case "global": p.global = r.ReadBool(); break;
                    case "discrete": p.discrete = r.ReadBool(); break;
                    case "labeled": p.labeled = r.ReadBool(); break;
                    case "distance": p.distance = r.ReadBool(); break;
                    case "labels": p.labels = ReadStringArray(ref r); break;
                    default: r.SkipValue(); break;
                }
            }
            return p;
        }

        static FmodSnapshotData[] ReadSnapshotArray(ref Reader r)
        {
            if (r.TryNull()) return new FmodSnapshotData[0];
            var list = new List<FmodSnapshotData>();
            r.Expect('[');
            bool first = true;
            while (!r.TryClose(']'))
            {
                if (!first) r.Expect(',');
                first = false;
                list.Add(ReadSnapshot(ref r));
            }
            return list.ToArray();
        }

        static FmodSnapshotData ReadSnapshot(ref Reader r)
        {
            if (r.TryNull()) return new FmodSnapshotData();
            var s = new FmodSnapshotData();
            r.Expect('{');
            bool first = true;
            while (!r.TryClose('}'))
            {
                if (!first) r.Expect(',');
                first = false;
                string key = r.ReadString();
                r.Expect(':');
                switch (key)
                {
                    case "path": s.path = r.ReadStringOrNull(); break;
                    case "priority": s.priority = r.ReadInt(); break;
                    case "intensity": s.intensity = r.ReadFloat(); break;
                    case "buses": s.buses = ReadIntArray(ref r); break;
                    case "properties": s.properties = ReadIntArray(ref r); break;
                    case "values": s.values = ReadFloatArray(ref r); break;
                    default: r.SkipValue(); break;
                }
            }
            return s;
        }

        static FmodInstrumentData[] ReadInstrumentArray(ref Reader r)
        {
            if (r.TryNull()) return new FmodInstrumentData[0];
            var list = new List<FmodInstrumentData>();
            r.Expect('[');
            bool first = true;
            while (!r.TryClose(']'))
            {
                if (!first) r.Expect(',');
                first = false;
                list.Add(ReadInstrument(ref r));
            }
            return list.ToArray();
        }

        static FmodInstrumentData ReadInstrument(ref Reader r)
        {
            if (r.TryNull()) return new FmodInstrumentData();
            var ins = new FmodInstrumentData();
            r.Expect('{');
            bool first = true;
            while (!r.TryClose('}'))
            {
                if (!first) r.Expect(',');
                first = false;
                string key = r.ReadString();
                r.Expect(':');
                switch (key)
                {
                    case "kind": ins.kind = r.ReadInt(); break;
                    case "clip": ins.clip = r.ReadInt(); break;
                    case "children": ins.children = ReadIntArray(ref r); break;
                    case "weights": ins.weights = ReadFloatArray(ref r); break;
                    case "shuffle": ins.shuffle = r.ReadBool(); break;
                    case "loopCount": ins.loopCount = r.ReadInt(); break;
                    case "volume": ins.volume = r.ReadFloat(); break;
                    case "pitch": ins.pitch = r.ReadFloat(); break;
                    case "volumeRandom": ins.volumeRandom = r.ReadFloat(); break;
                    case "pitchRandom": ins.pitchRandom = r.ReadFloat(); break;
                    case "startOffset": ins.startOffset = r.ReadFloat(); break;
                    case "startOffsetRandom": ins.startOffsetRandom = r.ReadFloat(); break;
                    case "trim": ins.trim = r.ReadInt(); break;
                    case "attack": ins.attack = r.ReadFloat(); break;
                    case "release": ins.release = r.ReadFloat(); break;
                    case "probability": ins.probability = r.ReadFloat(); break;
                    case "delayMin": ins.delayMin = r.ReadFloat(); break;
                    case "delayMax": ins.delayMax = r.ReadFloat(); break;
                    case "maxVoices": ins.maxVoices = r.ReadInt(); break;
                    case "event": ins.@event = r.ReadInt(); break;
                    case "snapshot": ins.snapshot = r.ReadInt(); break;
                    case "intensity": ins.intensity = r.ReadFloat(); break;
                    case "intervalMin": ins.intervalMin = r.ReadFloat(); break;
                    case "intervalMax": ins.intervalMax = r.ReadFloat(); break;
                    case "spawnRate": ins.spawnRate = r.ReadFloat(); break;
                    case "spawnCount": ins.spawnCount = r.ReadInt(); break;
                    default: r.SkipValue(); break;
                }
            }
            return ins;
        }

        static FmodEventData[] ReadEventArray(ref Reader r)
        {
            if (r.TryNull()) return new FmodEventData[0];
            var list = new List<FmodEventData>();
            r.Expect('[');
            bool first = true;
            while (!r.TryClose(']'))
            {
                if (!first) r.Expect(',');
                first = false;
                list.Add(ReadEvent(ref r));
            }
            return list.ToArray();
        }

        static FmodEventData ReadEvent(ref Reader r)
        {
            if (r.TryNull()) return new FmodEventData();
            var e = new FmodEventData();
            r.Expect('{');
            bool first = true;
            while (!r.TryClose('}'))
            {
                if (!first) r.Expect(',');
                first = false;
                string key = r.ReadString();
                r.Expect(':');
                switch (key)
                {
                    case "path": e.path = r.ReadStringOrNull(); break;
                    case "guid": e.guid = ReadIntArray(ref r); break;
                    case "banks": e.banks = ReadIntArray(ref r); break;
                    case "bus": e.bus = r.ReadInt(); break;
                    case "volume": e.volume = r.ReadFloat(); break;
                    case "pitch": e.pitch = r.ReadFloat(); break;
                    case "volumeRandom": e.volumeRandom = r.ReadFloat(); break;
                    case "pitchRandom": e.pitchRandom = r.ReadFloat(); break;
                    case "attack": e.attack = r.ReadFloat(); break;
                    case "release": e.release = r.ReadFloat(); break;
                    case "is3D": e.is3D = r.ReadBool(); break;
                    case "rolloff": e.rolloff = r.ReadInt(); break;
                    case "minDistance": e.minDistance = r.ReadFloat(); break;
                    case "maxDistance": e.maxDistance = r.ReadFloat(); break;
                    case "maxInstances": e.maxInstances = r.ReadInt(); break;
                    case "cooldown": e.cooldown = r.ReadFloat(); break;
                    case "priority": e.priority = r.ReadInt(); break;
                    case "oneshot": e.oneshot = r.ReadBool(); break;
                    case "length": e.length = r.ReadInt(); break;
                    case "snapshot": e.snapshot = r.ReadInt(); break;
                    case "parameters": e.parameters = ReadIntArray(ref r); break;
                    case "placements": e.placements = ReadPlacementArray(ref r); break;
                    case "markers": e.markers = ReadMarkerArray(ref r); break;
                    case "transitions": e.transitions = ReadTransitionArray(ref r); break;
                    case "tempos": e.tempos = ReadTempoArray(ref r); break;
                    case "automation": e.automation = ReadAutomationArray(ref r); break;
                    case "dynamics": e.dynamics = ReadDynamicsArray(ref r); break;
                    case "sends": e.sends = ReadFloatArray(ref r); break;
                    case "trackDynamics": e.trackDynamics = ReadTrackDynamicsArray(ref r); break;
                    default: r.SkipValue(); break;
                }
            }
            return e;
        }

        static FmodPlacementData[] ReadPlacementArray(ref Reader r)
        {
            if (r.TryNull()) return new FmodPlacementData[0];
            var list = new List<FmodPlacementData>();
            r.Expect('[');
            bool first = true;
            while (!r.TryClose(']'))
            {
                if (!first) r.Expect(',');
                first = false;
                list.Add(ReadPlacement(ref r));
            }
            return list.ToArray();
        }

        static FmodPlacementData ReadPlacement(ref Reader r)
        {
            if (r.TryNull()) return new FmodPlacementData();
            var p = new FmodPlacementData();
            r.Expect('{');
            bool first = true;
            while (!r.TryClose('}'))
            {
                if (!first) r.Expect(',');
                first = false;
                string key = r.ReadString();
                r.Expect(':');
                switch (key)
                {
                    case "instrument": p.instrument = r.ReadInt(); break;
                    case "start": p.start = r.ReadInt(); break;
                    case "length": p.length = r.ReadInt(); break;
                    case "async": p.async = r.ReadBool(); break;
                    case "sheet": p.sheet = r.ReadBool(); break;
                    case "volume": p.volume = r.ReadFloat(); break;
                    case "trackDynamics": p.trackDynamics = r.ReadInt(); break;
                    case "automation": p.automation = ReadIntArray(ref r); break;
                    case "parameters": p.parameters = ReadIntArray(ref r); break;
                    case "minimum": p.minimum = ReadFloatArray(ref r); break;
                    case "maximum": p.maximum = ReadFloatArray(ref r); break;
                    default: r.SkipValue(); break;
                }
            }
            return p;
        }

        static FmodMarkerData[] ReadMarkerArray(ref Reader r)
        {
            if (r.TryNull()) return new FmodMarkerData[0];
            var list = new List<FmodMarkerData>();
            r.Expect('[');
            bool first = true;
            while (!r.TryClose(']'))
            {
                if (!first) r.Expect(',');
                first = false;
                list.Add(ReadMarker(ref r));
            }
            return list.ToArray();
        }

        static FmodMarkerData ReadMarker(ref Reader r)
        {
            if (r.TryNull()) return new FmodMarkerData();
            var m = new FmodMarkerData();
            r.Expect('{');
            bool first = true;
            while (!r.TryClose('}'))
            {
                if (!first) r.Expect(',');
                first = false;
                string key = r.ReadString();
                r.Expect(':');
                switch (key)
                {
                    case "name": m.name = r.ReadStringOrNull(); break;
                    case "position": m.position = r.ReadInt(); break;
                    case "region": m.region = r.ReadBool(); break;
                    default: r.SkipValue(); break;
                }
            }
            return m;
        }

        static FmodTransitionData[] ReadTransitionArray(ref Reader r)
        {
            if (r.TryNull()) return new FmodTransitionData[0];
            var list = new List<FmodTransitionData>();
            r.Expect('[');
            bool first = true;
            while (!r.TryClose(']'))
            {
                if (!first) r.Expect(',');
                first = false;
                list.Add(ReadTransition(ref r));
            }
            return list.ToArray();
        }

        static FmodTransitionData ReadTransition(ref Reader r)
        {
            if (r.TryNull()) return new FmodTransitionData();
            var t = new FmodTransitionData();
            r.Expect('{');
            bool first = true;
            while (!r.TryClose('}'))
            {
                if (!first) r.Expect(',');
                first = false;
                string key = r.ReadString();
                r.Expect(':');
                switch (key)
                {
                    case "start": t.start = r.ReadInt(); break;
                    case "end": t.end = r.ReadInt(); break;
                    case "destination": t.destination = r.ReadInt(); break;
                    case "parameters": t.parameters = ReadIntArray(ref r); break;
                    case "minimum": t.minimum = ReadFloatArray(ref r); break;
                    case "maximum": t.maximum = ReadFloatArray(ref r); break;
                    case "stopping": t.stopping = r.ReadBool(); break;
                    case "quantization": t.quantization = r.ReadInt(); break;
                    case "quantizationCount": t.quantizationCount = r.ReadInt(); break;
                    case "chance": t.chance = r.ReadFloat(); break;
                    case "fadeOut": t.fadeOut = r.ReadInt(); break;
                    case "fadeIn": t.fadeIn = r.ReadInt(); break;
                    default: r.SkipValue(); break;
                }
            }
            return t;
        }

        static FmodTempoData[] ReadTempoArray(ref Reader r)
        {
            if (r.TryNull()) return new FmodTempoData[0];
            var list = new List<FmodTempoData>();
            r.Expect('[');
            bool first = true;
            while (!r.TryClose(']'))
            {
                if (!first) r.Expect(',');
                first = false;
                list.Add(ReadTempo(ref r));
            }
            return list.ToArray();
        }

        static FmodTempoData ReadTempo(ref Reader r)
        {
            if (r.TryNull()) return new FmodTempoData();
            var t = new FmodTempoData();
            r.Expect('{');
            bool first = true;
            while (!r.TryClose('}'))
            {
                if (!first) r.Expect(',');
                first = false;
                string key = r.ReadString();
                r.Expect(':');
                switch (key)
                {
                    case "position": t.position = r.ReadInt(); break;
                    case "bpm":
                    case "tempo": t.bpm = r.ReadFloat(); break;
                    case "upper":
                    case "timeSignatureUpper": t.upper = r.ReadInt(); break;
                    case "lower":
                    case "timeSignatureLower": t.lower = r.ReadInt(); break;
                    default: r.SkipValue(); break;
                }
            }
            return t;
        }

        static FmodAutomationData[] ReadAutomationArray(ref Reader r)
        {
            if (r.TryNull()) return new FmodAutomationData[0];
            var list = new List<FmodAutomationData>();
            r.Expect('[');
            bool first = true;
            while (!r.TryClose(']'))
            {
                if (!first) r.Expect(',');
                first = false;
                list.Add(ReadAutomation(ref r));
            }
            return list.ToArray();
        }

        static FmodAutomationData ReadAutomation(ref Reader r)
        {
            if (r.TryNull()) return new FmodAutomationData();
            var a = new FmodAutomationData();
            r.Expect('{');
            bool first = true;
            while (!r.TryClose('}'))
            {
                if (!first) r.Expect(',');
                first = false;
                string key = r.ReadString();
                r.Expect(':');
                switch (key)
                {
                    case "property": a.property = r.ReadInt(); break;
                    case "parameter": a.parameter = r.ReadInt(); break;
                    case "x": a.x = ReadFloatArray(ref r); break;
                    case "y": a.y = ReadFloatArray(ref r); break;
                    case "step": a.step = ReadBoolArray(ref r); break;
                    default: r.SkipValue(); break;
                }
            }
            return a;
        }

        static string[] ReadStringArray(ref Reader r)
        {
            if (r.TryNull()) return new string[0];
            var list = new List<string>();
            r.Expect('[');
            bool first = true;
            while (!r.TryClose(']'))
            {
                if (!first) r.Expect(',');
                first = false;
                list.Add(r.ReadStringOrNull() ?? "");
            }
            return list.ToArray();
        }

        static int[] ReadIntArray(ref Reader r)
        {
            if (r.TryNull()) return new int[0];
            var list = new List<int>();
            r.Expect('[');
            bool first = true;
            while (!r.TryClose(']'))
            {
                if (!first) r.Expect(',');
                first = false;
                list.Add(r.ReadInt());
            }
            return list.ToArray();
        }

        static float[] ReadFloatArray(ref Reader r)
        {
            if (r.TryNull()) return new float[0];
            var list = new List<float>();
            r.Expect('[');
            bool first = true;
            while (!r.TryClose(']'))
            {
                if (!first) r.Expect(',');
                first = false;
                list.Add(r.ReadFloat());
            }
            return list.ToArray();
        }

        static bool[] ReadBoolArray(ref Reader r)
        {
            if (r.TryNull()) return new bool[0];
            var list = new List<bool>();
            r.Expect('[');
            bool first = true;
            while (!r.TryClose(']'))
            {
                if (!first) r.Expect(',');
                first = false;
                list.Add(r.ReadBool());
            }
            return list.ToArray();
        }

        // ---------------------------------------------------------------- Minimal JSON Reader

        struct Reader
        {
            readonly string s;
            int pos;

            public Reader(string s)
            {
                this.s = s ?? "";
                this.pos = (this.s.Length > 0 && this.s[0] == '\uFEFF') ? 1 : 0;
            }

            public bool AtEnd { get { return pos >= s.Length; } }

            public void SkipWs()
            {
                while (pos < s.Length)
                {
                    char c = s[pos];
                    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') pos++;
                    else break;
                }
            }

            char Peek()
            {
                SkipWs();
                if (pos >= s.Length) throw new FormatException("Unexpected end of FMOD JSON");
                return s[pos];
            }

            public void Expect(char ch)
            {
                if (Peek() != ch) throw new FormatException("Expected '" + ch + "' at " + pos);
                pos++;
            }

            public bool TryClose(char ch)
            {
                SkipWs();
                if (pos < s.Length && s[pos] == ch) { pos++; return true; }
                return false;
            }

            public bool TryNull()
            {
                SkipWs();
                if (pos + 4 <= s.Length && string.CompareOrdinal(s, pos, "null", 0, 4) == 0 &&
                    (pos + 4 == s.Length || !char.IsLetterOrDigit(s[pos + 4])))
                {
                    pos += 4;
                    return true;
                }
                return false;
            }

            public bool ReadBool()
            {
                SkipWs();
                if (pos + 4 <= s.Length && string.CompareOrdinal(s, pos, "true", 0, 4) == 0) { pos += 4; return true; }
                if (pos + 5 <= s.Length && string.CompareOrdinal(s, pos, "false", 0, 5) == 0) { pos += 5; return false; }
                throw new FormatException("Expected boolean at " + pos);
            }

            string ReadNumberToken()
            {
                SkipWs();
                int start = pos;
                if (pos < s.Length && (s[pos] == '-' || s[pos] == '+')) pos++;
                while (pos < s.Length)
                {
                    char c = s[pos];
                    if ((c >= '0' && c <= '9') || c == '.' || c == 'e' || c == 'E' || c == '+' || c == '-') pos++;
                    else break;
                }
                if (pos == start) throw new FormatException("Expected number at " + start);
                return s.Substring(start, pos - start);
            }

            public int ReadInt()
            {
                string tok = ReadNumberToken();
                int iv;
                if (int.TryParse(tok, NumberStyles.Integer, CultureInfo.InvariantCulture, out iv)) return iv;
                double dv = double.Parse(tok, NumberStyles.Float, CultureInfo.InvariantCulture);
                return (int)dv;
            }

            public float ReadFloat()
            {
                string tok = ReadNumberToken();
                return float.Parse(tok, NumberStyles.Float, CultureInfo.InvariantCulture);
            }

            public string ReadStringOrNull()
            {
                return TryNull() ? null : ReadString();
            }

            static int Hex(char c)
            {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                throw new FormatException("Invalid hex digit '" + c + "'");
            }

            public string ReadString()
            {
                Expect('"');
                int start = pos;
                while (pos < s.Length)
                {
                    char c = s[pos];
                    if (c == '"') { string plain = s.Substring(start, pos - start); pos++; return plain; }
                    if (c == '\\') break;
                    pos++;
                }
                var sb = new StringBuilder(pos - start + 16);
                sb.Append(s, start, pos - start);
                while (pos < s.Length)
                {
                    char c = s[pos++];
                    if (c == '"') return sb.ToString();
                    if (c != '\\') { sb.Append(c); continue; }
                    if (pos >= s.Length) throw new FormatException("Unterminated escape");
                    char esc = s[pos++];
                    switch (esc)
                    {
                        case '"': sb.Append('"'); break;
                        case '\\': sb.Append('\\'); break;
                        case '/': sb.Append('/'); break;
                        case 'b': sb.Append('\b'); break;
                        case 'f': sb.Append('\f'); break;
                        case 'n': sb.Append('\n'); break;
                        case 'r': sb.Append('\r'); break;
                        case 't': sb.Append('\t'); break;
                        case 'u':
                            if (pos + 4 > s.Length) throw new FormatException("Truncated \\u escape");
                            int code = (Hex(s[pos]) << 12) | (Hex(s[pos + 1]) << 8) | (Hex(s[pos + 2]) << 4) | Hex(s[pos + 3]);
                            pos += 4;
                            if (code >= 0xD800 && code <= 0xDBFF)
                            {
                                if (pos + 6 <= s.Length && s[pos] == '\\' && s[pos + 1] == 'u')
                                {
                                    int low = (Hex(s[pos + 2]) << 12) | (Hex(s[pos + 3]) << 8) | (Hex(s[pos + 4]) << 4) | Hex(s[pos + 5]);
                                    if (low >= 0xDC00 && low <= 0xDFFF)
                                    {
                                        pos += 6;
                                        sb.Append((char)code);
                                        sb.Append((char)low);
                                        break;
                                    }
                                }
                                sb.Append('\uFFFD');
                            }
                            else if (code >= 0xDC00 && code <= 0xDFFF)
                            {
                                sb.Append('\uFFFD');
                            }
                            else sb.Append((char)code);
                            break;
                        default:
                            throw new FormatException("Invalid escape \\" + esc);
                    }
                }
                throw new FormatException("Unterminated string");
            }

            public void SkipValue()
            {
                char c = Peek();
                if (c == '{')
                {
                    pos++;
                    bool first = true;
                    while (!TryClose('}'))
                    {
                        if (!first) Expect(',');
                        first = false;
                        ReadString();
                        Expect(':');
                        SkipValue();
                    }
                }
                else if (c == '[')
                {
                    pos++;
                    bool first = true;
                    while (!TryClose(']'))
                    {
                        if (!first) Expect(',');
                        first = false;
                        SkipValue();
                    }
                }
                else if (c == '"') ReadString();
                else if (c == 't' || c == 'f') ReadBool();
                else if (TryNull()) { }
                else ReadNumberToken();
            }
        }
    }
}

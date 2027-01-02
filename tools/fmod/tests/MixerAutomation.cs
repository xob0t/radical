using System;
using System.Collections.Generic;
using System.IO;
using System.Reflection;
using UnityEngine;

namespace Radical.Fmod
{
    static class MixerAutomation
    {
        static IntPtr system;
        static readonly Dictionary<AudioSource, float[]> filters = new Dictionary<AudioSource, float[]>();
        static readonly Dictionary<int, float> gains = new Dictionary<int, float>();
        static int writes;

        static void Check(bool ok, string message)
        {
            if (!ok) throw new Exception(message);
        }

        static IntPtr Start(string path)
        {
            IntPtr description, handle;
            Check(FmodNative.M_System_GetEvent(system, path, out description) == 0, path);
            Check(FmodNative.FMOD_Studio_EventDescription_CreateInstance(description, out handle) == 0, "create " + path);
            Check(FmodNative.FMOD_Studio_EventInstance_Start(handle) == 0, "start " + path);
            FmodRuntime.LateTick();
            return handle;
        }

        static FmodVoice Voice(string name)
        {
            var voices = (List<FmodVoice>)typeof(FmodRuntime).GetField("usedVoices",
                BindingFlags.NonPublic | BindingFlags.Static).GetValue(null);
            foreach (var v in voices)
                if (v.Owner.Event.Data.path == "event:/" + name && v.Source.isPlaying) return v;
            throw new Exception("no live voice for " + name);
        }

        static void Set(string name, float value)
        {
            Check(FmodNative.M_System_SetParameterByName(system, name, value, true) == 0, name);
            FmodRuntime.LateTick();
        }

        static void CheckFilters(string name, float low, float q, float high)
        {
            float[] actual = filters[Voice(name).Source];
            Check(Math.Abs(actual[0] - low) < 0.01f && actual[1] == q && actual[2] == high &&
                actual[3] == (high > 0 ? 2f : 1f), name + " filters " + string.Join(",", actual));
        }

        static void CheckGain(FmodVoice voice, float expected)
        {
            float routed = voice.Source.volume * voice.BusInputScale * gains[voice.BusId];
            Check(voice.Source.isPlaying && Math.Abs(routed - expected) < 0.0001f &&
                Math.Abs(voice.AudibleVolume - expected) < 0.0001f, "routed gain " + routed);
        }

        static void TestRawBus()
        {
            // Ports can construct a bus directly without going through JSON normalization.
            var bus = new FmodBus { Data = new FmodBusData { path = "bus:/Raw" }, Fader = 0.25f, Vca = 0.5f };
            FmodRuntime.Data = FmodJson.EmptyData();
            FmodRuntime.Buses = new[] { bus };
            FmodRuntime.UpdateBuses();
            Check(bus.Gain == 0.25f, "raw bus retains its fader and resets VCA gain");
            var snapshot = new FmodSnapshotData { buses = new[] { 0 }, properties = new[] { 0 }, values = new[] { -80f } };
            FmodRuntime.Snapshots.Add(new FmodSnapshotUse { Data = snapshot, Intensity = 1f });
            FmodRuntime.UpdateBuses();
            Check(bus.Gain == 0f, "volume snapshot on raw bus");
            FmodRuntime.Snapshots.Clear();
            FmodRuntime.UpdateBuses();
            Check(bus.Gain == 0.25f, "raw bus after snapshot removal");
            FmodRuntime.Data = null;
        }

        static void Main(string[] args)
        {
            TestRawBus();
            FmodConfig.LoadEventsJson = delegate { return File.ReadAllText(args[0]); };
            FmodConfig.SkipCleanBusUpdates = delegate { return true; };
            FmodRuntime.TestClearBusEffectsSink = delegate { };
            FmodRuntime.TestSetBusSink = (bus, parent, pre, post) => gains[bus] = pre * post;
            FmodRuntime.TestSetSourceBusSink = delegate { };
            FmodRuntime.TestBusTapSink = delegate { };
            FmodRuntime.TestSetSourceFiltersSink = (source, low, lowQ, high, highQ) =>
            {
                filters[source] = new[] { low, lowQ, high, highQ };
                writes++;
            };
            Check(FmodNative.FMOD_Studio_System_Create(out system, 0x00020109u) == 0, "create system");
            Check(FmodNative.FMOD_Studio_System_Initialize(system, 32, 0, 0, IntPtr.Zero) == 0, "initialize");
            var clips = (AudioClip[])typeof(FmodRuntime).GetField("clips", BindingFlags.NonPublic | BindingFlags.Static)
                .GetValue(null);
            clips[0] = new AudioClip { samples = 96000, frequency = 48000 };

            var feed = Array.Find(FmodRuntime.Buses, b => b.Data.path == "bus:/Feed");
            Check(feed.Gain == 0, "default fader");
            Set("Level", 1f);
            Start("event:/Feed");
            var voice = Voice("Feed");
            float midpoint = (float)Math.Pow(10, (-20.0 - 10.0 / 7) / 20);
            Set("Level", 0.5f);
            Check(voice.BusId == 0 && Math.Abs(voice.Source.volume - midpoint) < 0.0001f, "direct fader");
            // An input tap keeps the source live even at the silent fader endpoint.
            Check(FmodRuntime.AcquireBusTap(feed, true), "input tap");
            FmodRuntime.LateTick();
            Check(voice.BusId == feed.MixerBusId && voice.Source.volume > 0, "feed route");
            Set("Level", 0f);
            CheckGain(voice, 0f);
            Set("Level", 0.5f);
            CheckGain(voice, midpoint);
            Set("Level", 1f);
            CheckGain(voice, 1f);
            Set("Level", 0f);
            CheckGain(voice, 0f);
            FmodRuntime.ReleaseBusTap(feed, true);

            Start("event:/Group");
            Check(writes == 0, "default 22 kHz must bypass");
            Set("Depth", 0f);
            CheckFilters("Group", 1000, 1, 0);
            Set("Depth", 10f);
            CheckFilters("Group", 4925, 1, 0);
            Set("Depth", 20f);
            CheckFilters("Group", 0, 1, 0);
            Set("Depth", 100f);
            Check(writes == 3, "unchanged cutoff must not write again");

            IntPtr room = Start("event:/Room");
            Start("event:/Bed");
            Start("event:/Parent");
            CheckFilters("Child", 0, 1, 80);
            CheckFilters("Room", 0, 1, 80);
            CheckFilters("Bed", 3500, 3, 0);
            int plays = AudioSource.TotalPlays;
            // Pause and inventory can each hold a use of the same snapshot.
            IntPtr pause = Start("snapshot:/Overlay");
            CheckFilters("Child", 512, 1, 80);
            CheckFilters("Room", 512, 1, 80);
            CheckFilters("Bed", 512, 1, 0);
            IntPtr inventory = Start("snapshot:/Overlay");
            Time.frameCount++;
            AudioSettings.dspTime += 0.02;
            FmodRuntime.Update();
            Check(FmodNative.FMOD_Studio_EventInstance_Stop(pause, 1) == 0, "unpause");
            FmodRuntime.LateTick();
            CheckFilters("Room", 512, 1, 80);
            Check(FmodNative.FMOD_Studio_EventInstance_Stop(inventory, 1) == 0, "close inventory");
            FmodRuntime.LateTick();
            CheckFilters("Room", 0, 1, 80);
            CheckFilters("Child", 0, 1, 80);
            CheckFilters("Bed", 3500, 3, 0);
            Check(AudioSource.TotalPlays == plays, "snapshot must update in place");

            Check(FmodNative.FMOD_Studio_EventInstance_SetPaused(room, true) == 0, "pause instance");
            FmodRuntime.LateTick();
            inventory = Start("snapshot:/Overlay");
            Check(FmodNative.FMOD_Studio_EventInstance_SetPaused(room, false) == 0, "resume instance");
            FmodRuntime.LateTick();
            CheckFilters("Room", 512, 1, 80);
            Check(FmodNative.FMOD_Studio_EventInstance_Stop(inventory, 1) == 0, "resume mix");
            FmodRuntime.LateTick();
            CheckFilters("Room", 0, 1, 80);
            Console.WriteLine("MIXER_AUTOMATION_OK");
        }
    }
}

using System;
using System.Collections.Generic;
using System.IO;
using System.Reflection;
using UnityEngine;

namespace Radical.Fmod
{
    // Test inspiration for tap position and effect ordering (boykopovar/OpenFmod, MIT):
    // https://github.com/boykopovar/OpenFmod/blob/aa87c6a4ee36f502931b71e88e880bc161a7e4e9/core/src/Studio/Bus/Effects.cpp#L31-L38
    static class Sidechain
    {
        struct Route
        {
            internal int Parent;
            internal float Pre, Post;
        }

        static readonly Dictionary<int, Route> routes = new Dictionary<int, Route>();
        static readonly List<int> keys = new List<int>();
        static int effectBus, sendBus, sendTarget, inputTap;
        static float sendGain;

        static void Check(bool ok, string what)
        {
            if (!ok) throw new Exception(what);
        }

        static void Near(double actual, double expected, string what)
        {
            Check(Math.Abs(actual - expected) < 0.0001, what + " got " + actual + ", expected " + expected);
        }

        internal static void Compressor(int bus, float threshold, float ratio, bool external, int key)
        {
            if (!external) { effectBus = bus; return; }
            Check(bus == Bus("Bed").MixerBusId && threshold == -39 && ratio == 23 && key > 0, "compressor binding");
            keys.Add(key);
        }

        static FmodBus Bus(string name)
        {
            return Array.Find(FmodRuntime.Buses, b => b.Data.path == "bus:/" + name);
        }

        // Follow the captured SetBus commands. Native compressors read the key after pre gain
        // and before post gain. The synthetic insert is unity, so no envelope simulation is needed.
        static double Gain(int bus, int key)
        {
            double gain = 1;
            for (int depth = 0; bus != 0 && depth < 64; depth++)
            {
                Route r = routes[bus];
                gain *= r.Pre;
                if (bus == key) return gain;
                gain *= r.Post;
                bus = r.Parent;
            }
            Check(bus == 0 && key == 0, "unreachable key or parent cycle");
            return gain;
        }

        static void AdvanceFrame()
        {
            Time.frameCount++;
            AudioSettings.dspTime += 0.02;
            FmodRuntime.Update();
        }

        static void Main(string[] args)
        {
            string mode = args[1];
            int headroom = int.Parse(args[2]);
            bool fallback = mode == "full" || mode == "legacy";
            bool sends = mode != "vita";
            FmodConfig.LoadEventsJson = delegate { return File.ReadAllText(args[0]); };
            FmodRuntime.TestClearBusEffectsSink = delegate { };
            FmodRuntime.TestSetBusSink = (bus, parent, pre, post) =>
                routes[bus] = new Route { Parent = parent, Pre = pre, Post = post };
            FmodRuntime.TestBusTapSink = (bus, on, input) => { if (input) inputTap = on ? bus : 0; };
            FmodRuntime.TestSetBusSendSink = (bus, target, gain) =>
            {
                sendBus = bus;
                sendTarget = target;
                sendGain = gain;
                return true;
            };
            AudioSource source = null;
            int sourceBus = 0;
            float scale = 0;
            FmodRuntime.TestSetSourceBusSink = (s, bus, gain) => { source = s; sourceBus = bus; scale = gain; };

            IntPtr system, desc, handle;
            Check(FmodNative.FMOD_Studio_System_Create(out system, 0x00020109u) == 0, "create");
            Check(FmodNative.FMOD_Studio_System_Initialize(system, 32, 0, 0, IntPtr.Zero) == 0, "init");
            var clips = (AudioClip[])typeof(FmodRuntime).GetField("clips", BindingFlags.NonPublic | BindingFlags.Static)
                .GetValue(null);
            clips[0] = new AudioClip { samples = 96000, frequency = 48000 };
            Near(FmodRuntime.VoiceHeadroom, headroom, "headroom");
            FmodBus feed = Bus("Group/Feed"), preKey = Bus("Group/Pre"), wet = Bus("Group/Wet");
            int id = feed.MixerBusId, wetId = wet.MixerBusId;
            bool activePre = mode != "inactive";
            Check(keys.Count == (activePre ? 3 : 2), "active detectors");
            if (activePre) Check(keys[1] == preKey.MixerBusId, "pre key");
            int wetKey = keys[keys.Count - 1];
            Check(effectBus == (mode == "bypass" ? 0 : id), "original insert");
            Check((keys[0] != id) == (!fallback && mode != "bypass"), "post insert tap");
            Check((wetKey != wetId) == (!fallback && sends), "post send tap");
            Check(FmodRuntime.AcquireBusTap(feed, true) && inputTap == id, "input FFT stays before insert");
            Check(FmodNative.M_System_GetEvent(system, "event:/0", out desc) == 0, "description");
            Check(FmodNative.FMOD_Studio_EventDescription_CreateInstance(desc, out handle) == 0, "instance");
            Check(FmodNative.FMOD_Studio_EventInstance_Start(handle) == 0, "start");
            FmodRuntime.LateTick();

            preKey.Fader = wet.Fader = 0.25f;
            Bus("Group").Fader = 0.5f;
            FmodRuntime.UpdateBuses();
            if (activePre) Near(Gain(preKey.MixerBusId, keys[1]), mode == "legacy" ? 0.25 : 1, "pre-fader key");
            Near(Gain(wetId, wetKey), fallback ? 1 : 0.25, "wet key");
            Near(Gain(wetId, 0) * headroom, 0.125, "wet output");
            if (sends)
            {
                Check(sendBus == wetId && sendTarget == Bus("Return").MixerBusId, "send routing");
                Near(sendGain * routes[wetId].Pre, 1, "send before fader");
            }
            else Check(sendBus == 0, "lean profile suppresses sends");

            double[] own = { 0, 0.1, Math.Pow(10, -6.0 / 20), 1 };
            double[] reduction = { 0, 0, 12.43478261, 18.17391304 };
            foreach (int level in new[] { 3, 2, 1, 0, 3 })
            {
                Check(FmodNative.M_System_SetParameterByName(system, "Level", level, true) == 0, "level");
                FmodRuntime.LateTick();
                Check(sourceBus == id && source.isPlaying, "tapped voice remains routed");
                Near(source.volume * scale, 1, "FFT input at level " + level);
                Near(Gain(id, 0) * headroom, own[level] * 0.5, "output at level " + level);
                double detector = Gain(id, keys[0]);
                Near(detector, fallback ? 1 : own[level], "key at level " + level);
                // Hold linked detector norm at -20 dB before own gain, threshold -39 dB, ratio 23:1.
                double db = Math.Max(0, 19 + 20 * Math.Log10(Math.Max(detector, 1e-12))) * (1 - 1.0 / 23);
                Near(db, reduction[fallback ? 3 : level], "settled reduction at level " + level);
            }
            FmodRuntime.ReleaseBusTap(feed, true);
            Check(inputTap == 0, "FFT released");
            if (mode == "pc")
            {
                // Acquiring an output tap promotes the formerly folded parent to a native bus.
                // Mute that parent and lower the sender, keeping their product at zero.
                Check(FmodRuntime.AcquireBusTap(feed, false) && feed.Parent.MixerBusId > 0, "native parent");
                feed.Parent.Muted = true;
                FmodRuntime.UpdateBuses();
                feed.Fader = 0.25f;
                FmodRuntime.UpdateBuses();
                Near(Gain(id, keys[0]), 0.25, "key independent of parent mute");
                Near(Gain(id, 0), 0, "muted output");
                feed.Parent.Muted = false;
                FmodRuntime.UpdateBuses();
                Near(Gain(id, 0) * headroom, 0.125, "restored output");
                FmodRuntime.ReleaseBusTap(feed, false);
            }
            // No FFT taps remain. A pre-fader key still gets signal at own zero.
            AudioSource postSource = source;
            Check(FmodNative.M_System_GetEvent(system, "event:/2", out desc) == 0, "pre description");
            Check(FmodNative.FMOD_Studio_EventDescription_CreateInstance(desc, out handle) == 0, "pre instance");
            Check(FmodNative.FMOD_Studio_EventInstance_Start(handle) == 0, "pre start");
            FmodRuntime.LateTick();
            AudioSource preSource = source;
            Check(preSource != postSource && sourceBus == preKey.MixerBusId && preSource.isPlaying, "pre playing");
            preKey.Fader = 0;
            AdvanceFrame();
            bool prePlaying = preSource.isPlaying;
            feed.Parent.Muted = true;
            AdvanceFrame();
            Check(postSource.isPlaying == !fallback, "post key lost at muted ancestor without FFT");
            Check(prePlaying == (activePre && mode != "legacy"), "pre key retention at own zero without FFT");
            feed.Fader = 0;
            AdvanceFrame();
            Check(!postSource.isPlaying, "post key kept silent sender at own zero");
            Console.WriteLine("SIDECHAIN_OK");
        }
    }
}

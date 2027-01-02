using System;
using System.IO;
using System.Reflection;
using UnityEngine;

namespace Radical.Fmod
{
    static class TrackEq
    {
        static void Check(bool condition, string message)
        {
            if (!condition) throw new Exception(message);
        }

        static void Tick()
        {
            AudioSettings.dspTime += 0.02;
            Time.frameCount++;
            FmodRuntime.LateTick();
        }

        static void Main(string[] args)
        {
            var placements = FmodJson.Deserialize(@"{
                ""events"":[{""placements"":[{}, {""threeBandEq"":null}, {""threeBandEq"":{""future"":[1]}},
                    {""threeBandEq"":{""midDb"":-21,""highDb"":-2,""lowHz"":460,""highHz"":2400,""slope"":2}}]}]}")
                .events[0].placements;
            Check(placements[0].threeBandEq == null && placements[1].threeBandEq == null, "legacy and null bypass");
            var defaults = placements[2].threeBandEq;
            Check(defaults.lowDb == 0 && defaults.midDb == 0 && defaults.highDb == 0 &&
                  defaults.lowHz == 400 && defaults.highHz == 4000 && defaults.slope == 1, "flat EQ defaults");
            var custom = placements[3].threeBandEq;
            Check(custom.midDb == -21 && custom.highDb == -2 && custom.lowHz == 460 &&
                  custom.highHz == 2400 && custom.slope == 2, "non-default crossovers and slope");

            FmodConfig.LoadEventsJson = delegate { return File.ReadAllText(args[0]); };
            FmodRuntime.TestClearBusEffectsSink = delegate { };
            FmodRuntime.TestSetBusSink = delegate { };
            FmodRuntime.TestSetSourceBusSink = delegate { };
            FmodRuntime.TestBusTapSink = delegate { };
            Check(FmodRuntime.Initialize(), "load exported event");
            var clips = (AudioClip[])typeof(FmodRuntime).GetField("clips", BindingFlags.NonPublic | BindingFlags.Static)
                .GetValue(null);
            clips[0] = new AudioClip { samples = 96000, frequency = 48000 };
            int writes = 0;
            AudioSource pooled = null;
            FmodThreeBandEqData current = null;
            FmodRuntime.TestSetSourceThreeBandEqSink = delegate(AudioSource source, FmodThreeBandEqData eq)
            {
                Check(source != null && !source.isPlaying, "set before Play, clear after Stop");
                Check(pooled == null || pooled == source, "expected pooled source reuse");
                pooled = source;
                current = eq;
                writes++;
            };
            var instance = new FmodInstance();
            instance.Reset(FmodRuntime.Events[0]);
            instance.Start();
            Tick();
            Check(writes == 1 && pooled.isPlaying && current != null, "initial layer EQ");
            Check(current.lowDb == 4.5f && current.midDb == -1 && current.highDb == -22 &&
                  current.lowHz == 400 && current.highHz == 4000 && current.slope == 1, "exported settings");
            Tick();
            Check(writes == 1, "no per-tick writes");
            instance.SetPaused(true);
            Tick();
            Check(writes == 2 && current == null && !pooled.isPlaying, "clear on return to pool");
            instance.SetPaused(false);
            Tick();
            Check(writes == 3 && current != null && pooled.isPlaying, "restore asynchronous voice EQ");
            instance.Seek(7900);
            Tick();
            Check(writes == 4 && current == null && pooled.isPlaying, "delayed layer reuses dry source");
            instance.Stop(true);
            Check(writes == 4 && !pooled.isPlaying, "no redundant dry reset");
            Console.WriteLine("TRACK_EQ_OK");
        }
    }
}

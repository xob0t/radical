using System;
using System.Collections.Generic;
using System.Reflection;
using UnityEngine;

namespace Radical.Fmod
{
    static class SelectorPlayback
    {
        const BindingFlags Helpers = BindingFlags.NonPublic | BindingFlags.Static;

        static void Check(bool ok, string label)
        {
            if (!ok) throw new Exception(label);
        }

        static List<FmodVoice> Voices(FmodInstance instance)
        {
            return (List<FmodVoice>)typeof(VoiceRevive).GetMethod("VoicesOf", Helpers)
                .Invoke(null, new object[] { instance });
        }

        static AudioClip[] Setup(FmodData data)
        {
            AudioSettings.dspTime = 0;
            var clips = new AudioClip[data.clips.Length];
            for (int i = 0; i < clips.Length; i++)
                clips[i] = new AudioClip { samples = data.clips[i].samples, frequency = data.clips[i].rate };
            typeof(VoiceRevive).GetMethod("SetupPool", Helpers).Invoke(null, new object[] { 4, data, clips });
            FmodRuntime.Globals = new float[data.parameters.Length];
            return clips;
        }

        static FmodInstance Start(double dsp = 0)
        {
            var instance = new FmodInstance();
            instance.Reset(FmodRuntime.Events[0]);
            instance.StartAt(dsp, 0);
            return instance;
        }

        static void Links()
        {
            var data = FmodJson.Deserialize(@"{
                ""parameters"":[{""global"":true,""maximum"":3},
                              {""maximum"":4,""defaultValue"":3,""discrete"":true},
                              {""maximum"":2,""defaultValue"":1}],
                ""events"":[{""path"":""event:/Links"",""snapshot"":-1,""parameters"":[2,0,1],
                    ""parameterLinks"":[
                        {""source"":2,""target"":0,""x"":[0,4],""y"":[0,8]},
                        {""source"":1,""target"":2,""x"":[0,1,2],""y"":[0,1.5,4],""step"":[true,true]}]}]
            }");
            Setup(data);
            var inst = new FmodInstance();
            inst.Reset(FmodRuntime.Events[0]);
            FmodRuntime.Globals[0] = 0.75f;
            Check(inst.Parameter(0) == 0 && inst.Parameter(2) == 0, "step holds before knot");
            FmodRuntime.Globals[0] = 1;
            Check(inst.Parameter(2) == 2 && inst.Parameter(0) == 2, "exact step, discrete rounding and clamp");
            FmodRuntime.Globals[0] = 2;
            Check(inst.Parameter(2) == 4, "last knot follows live global");
            data.events[0].parameterLinks[1].source = 0;
            Check(inst.Parameter(2) == 3 && inst.Parameter(0) == 1, "cyclic links fall back to local values");
            data.events[0].parameterLinks[1].source = 42;
            Check(inst.Parameter(0) == 1, "invalid source falls back to local value");
            data.events[0].parameterLinks = null;
            inst.SetParameter(2, 1);
            Check(inst.Parameter(2) == 1, "older data without links");
        }

        static void Selectors()
        {
            var data = FmodJson.Deserialize(@"{
                ""clips"":[{""samples"":48000,""rate"":48000},{""samples"":48000,""rate"":48000}],
                ""instruments"":[
                    {""kind"":1,""clip"":-1,""children"":[1],""probability"":100,""volume"":-1},
                    {""kind"":1,""clip"":-1,""children"":[2,3,4],""loopCount"":-1,""volume"":-2},
                    {""kind"":0,""clip"":0,""volume"":-3},
                    {""kind"":1,""clip"":-1,""children"":[]},
                    {""kind"":0,""clip"":1}],
                ""events"":[{""path"":""event:/Sequence"",""snapshot"":-1,""length"":48000,
                    ""placements"":[{""instrument"":0,""length"":48000}]}]
            }");
            AudioClip[] clips = Setup(data);
            Check(FmodRuntime.Events[0].Clips.Length == 2, "preload reaches grandchildren");
            var instance = Start();
            var voices = Voices(instance);
            Check(voices.Count == 1 && voices[0].Source.clip == clips[0], "first nested selection");
            Check(voices[0].Db == -6 && voices[0].Loop, "nested gain and loop");
            instance.Stop(true);
            instance = Start();
            Check(Voices(instance).Count == 0, "an empty choice is not rerolled");
            instance.Stop(true);
            instance = Start();
            Check(Voices(instance).Count == 1 && Voices(instance)[0].Source.clip == clips[1], "sequence advances once");
            instance.Stop(true);

            foreach (int child in new[] { -1, 99, 0 })
            {
                data.instruments[1].children = new[] { child };
                Setup(data);
                instance = Start();
                Check(Voices(instance).Count == 0, "invalid or cyclic branch");
                instance.Stop(true);
            }
        }

        static void ShortClips()
        {
            var data = FmodJson.Deserialize(@"{
                ""clips"":[{""samples"":412,""rate"":48000}],
                ""instruments"":[{""kind"":0,""clip"":0,""probability"":100}],
                ""events"":[{""path"":""event:/Short"",""snapshot"":-1,""length"":48000,
                    ""placements"":[{""instrument"":0,""length"":413}]}]
            }");
            foreach (int samples in new[] { 0, 412, 959, 960, 961, 48000 })
            {
                data.clips[0].samples = samples;
                Setup(data);
                const double when = 0.003;
                var inst = Start(when);
                var voices = Voices(inst);
                Check(voices.Count == (samples == 0 ? 0 : 1), "fresh clip " + samples);
                if (samples != 0)
                {
                    var source = voices[0].Source;
                    double end = when + Math.Min(samples, 413) / 48000.0;
                    Check(source.scheduledStart == when, "sub-frame onset");
                    Check(Math.Abs(source.scheduledEnd - end) < 1e-7, "clip or region end");
                    AudioSettings.dspTime = 0.02;
                    Time.frameCount++;
                    inst.Update(0.02);
                    Check(voices.Count == 0 && source.playCount == 1, "short sound ends once");
                }
                inst.Stop(true);
            }
        }

        static void AutomatedPitch()
        {
            var data = FmodJson.Deserialize(@"{
                ""clips"":[{""samples"":480,""rate"":48000}],
                ""instruments"":[{""kind"":0,""clip"":0,""probability"":100}],
                ""events"":[{""path"":""event:/Pitch"",""snapshot"":-1,""length"":4800,
                    ""automation"":[{""parameter"":-1,""property"":1,""x"":[0,4800],""y"":[-12,-12]}],
                    ""placements"":[{""instrument"":0,""length"":4800,""automation"":[0]}]}]
            }");
            Setup(data);
            var inst = Start();
            var source = Voices(inst)[0].Source;
            Check(source.pitch == 0.5f && Math.Abs(source.scheduledEnd - 0.02) < 1e-7,
                "pitch automation extends short sound to its actual duration");
            inst.Stop(true);
        }

        static void SheetLoops()
        {
            var data = FmodJson.Deserialize(@"{
                ""clips"":[{""samples"":4800,""rate"":48000}],
                ""instruments"":[
                    {""kind"":1,""clip"":-1,""children"":[1],""probability"":100},
                    {""kind"":1,""clip"":-1,""children"":[2],""loopCount"":1},
                    {""kind"":0,""clip"":0}],
                ""events"":[{""path"":""event:/Sheet"",""snapshot"":-1,""length"":0,
                    ""placements"":[{""instrument"":0,""sheet"":true,""async"":true}]}]
            }");
            foreach (int turns in new[] { 1, -1 })
            {
                data.instruments[1].loopCount = turns;
                Setup(data);
                var inst = Start();
                Check(Voices(inst).Count == 1 && Voices(inst)[0].Loop, "nested sheet loop started");
                AudioSettings.dspTime = 0.199;
                Check(inst.Update(0.199) && Voices(inst).Count == 1, "second turn audible");
                AudioSettings.dspTime = 0.201;
                Check(inst.Update(0.201) == (turns < 0), "only infinite sheet loop stays alive");
                Check(Voices(inst).Count == (turns < 0 ? 1 : 0), "no extra turn after finite loop");
                inst.Stop(true);
            }
        }

        static void Main()
        {
            Links();
            Selectors();
            ShortClips();
            AutomatedPitch();
            SheetLoops();
            Console.WriteLine("SELECTOR_PLAYBACK_OK");
        }
    }
}

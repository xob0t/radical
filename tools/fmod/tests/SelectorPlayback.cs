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

        static bool Tick(FmodInstance instance, double now)
        {
            AudioSettings.dspTime = now;
            Time.frameCount++;
            return instance.Update(now);
        }

        static void StopConditions()
        {
            // Return to the first half until released, then play the second half exactly once.
            var data = FmodJson.Deserialize(@"{
                ""clips"":[{""samples"":24000,""rate"":48000}],
                ""instruments"":[{""kind"":0,""clip"":0,""probability"":100}],
                ""events"":[{""path"":""event:/Cycle"",""snapshot"":-1,""length"":48000,
                    ""placements"":[{""instrument"":0,""length"":24000},
                        {""instrument"":0,""start"":24000,""length"":24000,""stopping"":true}],
                    ""transitions"":[{""start"":24000,""end"":24000,""destination"":0,
                        ""stopping"":true,""invertStopping"":true,""chance"":100}]}]
            }");
            Setup(data);
            var instance = Start();
            Check(Tick(instance, 0.60) && Math.Abs(instance.TimelineMilliseconds - 100) <= 1, "returned while running");
            var returning = Voices(instance)[0];
            Check(returning.Source.timeSamples == 4800, "return sample " + returning.Source.timeSamples);
            Check(Math.Abs(returning.EndDsp - 1.0) < 1e-7, "return deadline");
            Check(Tick(instance, 1.15) && instance.State == FmodInstance.PLAYING, "held past natural end");
            instance.Stop(false);
            Check(instance.State == FmodInstance.STOPPING, "release requested");
            Check(Tick(instance, 1.55) && Math.Abs(instance.TimelineMilliseconds - 550) <= 1, "left loop while stopping");
            Check(Voices(instance).Count == 1 && Voices(instance)[0].Placement == 1, "release placement");
            Check(!Tick(instance, 2.01) && instance.State == FmodInstance.STOPPED, "release ended");

            Setup(data);
            instance = Start();
            Check(Tick(instance, 0.45), "inside lookahead before the return");
            instance.Stop(false);
            Check(Tick(instance, 0.55) && Math.Abs(instance.TimelineMilliseconds - 550) <= 1,
                "release inside lookahead cancels the pending return");
            Check(Voices(instance).Count == 1 && Voices(instance)[0].Placement == 1, "entered release on time");
            var release = Voices(instance)[0];
            Check(release.Source.timeSamples == 2400, "release sample " + release.Source.timeSamples);
            Check(Math.Abs(release.EndDsp - 1.0) < 1e-7 && Math.Abs(release.Source.scheduledEnd - 1.0) < 1e-7,
                "release retained original deadline");
            Check(!Tick(instance, 1.01), "no extra turn during release");

            // A stop-only exit can take precedence over an unconditional return at the same point.
            var repeat = data.events[0].transitions[0];
            var exit = new FmodTransitionData { start = 24000, end = 24000, destination = 24000,
                chance = 100, stopping = true, parameters = new int[0] };
            data.events[0].transitions = new[] { exit, repeat };
            repeat.stopping = repeat.invertStopping = false;
            Setup(data);
            instance = Start();
            Check(Tick(instance, 0.45), "pending stop-only exit");
            instance.Stop(false);
            Check(Tick(instance, 0.55) && Voices(instance).Count == 1 && Voices(instance)[0].Placement == 1,
                "stop-only exit wins over a later unconditional return");
            Check(!Tick(instance, 1.01), "positive release ended");
            repeat.stopping = repeat.invertStopping = true;
            data.events[0].transitions = new[] { repeat };

            // At half speed a 50 ms delay consumes 1,200 frames at 48 kHz.
            data.events[0].automation = new[] { new FmodAutomationData {
                property = 1, parameter = -1, x = new[] { 0f, 48000f }, y = new[] { -12f, -12f } } };
            data.events[0].placements[1].automation = new[] { 0 };
            Setup(data);
            instance = Start();
            Tick(instance, 0.45);
            instance.Stop(false);
            Tick(instance, 0.55);
            release = Voices(instance)[0];
            Check(release.Source.timeSamples == 1200, "automated release sample " + release.Source.timeSamples);
            Check(Math.Abs(release.EndDsp - 1.0) < 1e-7, "automated release deadline");
            instance.Stop(true);
            data.events[0].placements[1].automation = new int[0];

            // A finite loop may already be on its last turn or entirely elapsed.
            data.clips[0].samples = 960;
            data.instruments[0].loopCount = 1;
            foreach (double now in new[] { 0.53, 0.55 })
            {
                Setup(data);
                instance = Start();
                Tick(instance, 0.45);
                instance.Stop(false);
                Tick(instance, now);
                if (now < 0.54)
                {
                    release = Voices(instance)[0];
                    Check(release.Source.timeSamples == 480 && Math.Abs(release.EndDsp - 0.54) < 1e-7,
                        "remaining finite turn");
                }
                else Check(Voices(instance).Count == 0, "expired finite loop cannot restart");
                instance.Stop(true);
            }
            data.instruments[0].loopCount = 0;

            // A stream spanning the return can keep playing the same voice through its tail.
            data.clips[0].stream = true;
            data.clips[0].samples = 48000;
            data.events[0].placements = new[] { data.events[0].placements[0] };
            data.events[0].placements[0].length = 48000;
            Setup(data);
            instance = Start();
            var source = Voices(instance)[0].Source;
            Check(Tick(instance, 0.01), "stream return still cancellable 490 ms before the edge");
            instance.Stop(false);
            Check(Tick(instance, 0.60) && Voices(instance).Count == 1 && Voices(instance)[0].Source == source &&
                  source.playCount == 1 && Math.Abs(instance.TimelineMilliseconds - 600) <= 1, "no stream restart");
            Check(!Tick(instance, 1.01), "stream ended at original deadline");

            // The first eligible grid point is 0.5 s. A zero-chance return must
            // leave the original timeline alone, even after repeated updates.
            var transition = data.events[0].transitions[0];
            transition.start = 19200;
            transition.end = 28800;
            transition.quantization = 2;
            transition.quantizationCount = 2;
            foreach (int chance in new[] { 0, 100 })
            {
                transition.chance = chance;
                Setup(data);
                instance = Start();
                Check(Tick(instance, 0.25) && Tick(instance, 0.45), "pending quantized decision");
                Check(Tick(instance, 0.55) && Math.Abs(instance.TimelineMilliseconds - (chance == 0 ? 550 : 50)) <= 1,
                    "quantized chance evaluated on the grid");
                instance.Stop(true);
            }

            // A gated instrument can silence its own retrigger, but cannot break an
            // unconditional timeline loop. Only a transition can supply a release path.
            data = FmodJson.Deserialize(@"{
                ""clips"":[{""samples"":48000,""rate"":48000}],
                ""instruments"":[{""kind"":0,""clip"":0,""probability"":100}],
                ""events"":[{""path"":""event:/GatedLoop"",""snapshot"":-1,""length"":48000,""release"":0.2,
                    ""placements"":[{""instrument"":0,""length"":48000,""stopping"":true,""invertStopping"":true}],
                    ""transitions"":[{""start"":48000,""end"":48000,""destination"":0,""chance"":100}]}]
            }");
            Setup(data);
            instance = Start();
            Check(Tick(instance, 0.2) && Voices(instance).Count == 1, "gated placement playing");
            instance.Stop(false);
            Check(Tick(instance, 0.3) && instance.State == FmodInstance.STOPPING, "normal release envelope");
            Check(!Tick(instance, 0.41) && instance.State == FmodInstance.STOPPED, "release before next loop");
        }

        static void RangeConditions()
        {
            var data = FmodJson.Deserialize(@"{
                ""parameters"":[{""maximum"":3,""defaultValue"":1}],
                ""clips"":[{""samples"":48000,""rate"":48000}],
                ""instruments"":[{""kind"":0,""clip"":0,""probability"":100}],
                ""events"":[{""path"":""event:/Boundary"",""snapshot"":-1,""length"":48000,""parameters"":[0],
                    ""placements"":[{""instrument"":0,""length"":48000,""parameters"":[0],
                        ""minimum"":[0],""maximum"":[1],""exclusiveMaximum"":[true]}]}]
            }");
            var gate = data.events[0].placements[0];
            Check(gate.exclusiveMaximum[0], "parsed half-open range");
            foreach (bool discrete in new[] { false, true })
            {
                data.parameters[0].discrete = discrete;
                foreach (bool? exclusive in new bool?[] { null, false, true })
                {
                    gate.exclusiveMaximum = exclusive.HasValue ? new[] { exclusive.Value } : null;
                    Setup(data);
                    var instance = Start();
                    Check(Voices(instance).Count == ((exclusive ?? discrete) ? 0 : 1), "upper edge or legacy default");
                    instance.Stop(true);
                }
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

        static void StreamReturn(bool stream, double stopAt, bool expectReturn)
        {
            // At 2 s either continue into the tail or crossfade back to 0.5 s.
            var data = FmodJson.Deserialize(@"{
                ""clips"":[{""samples"":144000,""rate"":48000}],
                ""instruments"":[{""kind"":0,""clip"":0,""probability"":100}],
                ""events"":[{""path"":""event:/Return"",""snapshot"":-1,""length"":144000,
                    ""placements"":[{""instrument"":0,""length"":144000}],
                    ""transitions"":[{""start"":96000,""end"":96000,""destination"":24000,
                        ""fadeIn"":48000,""fadeOut"":48000,""chance"":100,
                        ""stopping"":true,""invertStopping"":true}]}]
            }");
            data.clips[0].stream = stream;
            Setup(data);
            var instance = Start();
            Check(Tick(instance, 1.51) && Voices(instance).Count == 1, "return still cancellable inside stream lookahead");
            if (stopAt > 1.51) Check(Tick(instance, stopAt), "before release");
            Check(Voices(instance).Count == (expectReturn ? 2 : 1), "return scheduled before release at " + stopAt);
            instance.Stop(false);
            Check(Tick(instance, 2.05) && Math.Abs(instance.TimelineMilliseconds - (expectReturn ? 550 : 2050)) <= 1,
                "release respected the planned branch at " + stopAt);
            if (expectReturn)
                Check(Tick(instance, 3.55) && Math.Abs(instance.TimelineMilliseconds - 2050) <= 1 &&
                    Voices(instance).Count == 1, "release skips the following return");
            Check(!Tick(instance, expectReturn ? 4.51 : 3.01), "tail ended after release");
        }

        static void StreamReturnIntoExit()
        {
            // No fades. The return at 2 s lands in a stop-only region.
            var data = FmodJson.Deserialize(@"{
                ""clips"":[{""samples"":144000,""rate"":48000,""stream"":true}],
                ""instruments"":[{""kind"":0,""clip"":0,""probability"":100}],
                ""events"":[{""path"":""event:/Exit"",""snapshot"":-1,""length"":144000,
                    ""placements"":[{""instrument"":0,""length"":144000},
                        {""instrument"":0,""start"":23040,""length"":4800}],
                    ""transitions"":[
                        {""start"":0,""end"":48000,""destination"":48000,""chance"":100,""stopping"":true},
                        {""start"":96000,""end"":96000,""destination"":0,""chance"":100,
                            ""stopping"":true,""invertStopping"":true}]}]
            }");
            Setup(data);
            var instance = Start();
            Check(Voices(instance).Count == 2, "ordinary stream placement at 480 ms uses full lookahead");
            Check(Tick(instance, 1.56) && Tick(instance, 1.75), "committed no-fade return");
            instance.Stop(false);
            instance.Volume = 0;
            Check(Tick(instance, 1.80) && Voices(instance).Count == 0, "exit planned while muted");
            instance.Volume = 1;
            Check(Tick(instance, 1.85) && Voices(instance).Count == 3, "restore outgoing, return and exit");
            Check(Voices(instance).Exists(v => Math.Abs(v.StartDsp - 2) < 1e-6 &&
                Math.Abs(v.EndDsp - 2.2) < 1e-6 && v.Source.timeSamples == 0), "restored return fills the gap");
            instance.Volume = 0;
            Tick(instance, 1.99);
            instance.Volume = 1;
            Check(Tick(instance, 2.1) && Voices(instance).Count == 2 &&
                Voices(instance).Exists(v => Math.Abs(v.EndDsp - 2.2) < 1e-6 && Math.Abs(v.Source.timeSamples - 4800) <= 1),
                "second restore resumes inside the intermediate occurrence");
            Check(Tick(instance, 2.18) && Math.Abs(instance.TimelineMilliseconds - 180) <= 1,
                "already planned prefix survives release");
            Check(Voices(instance).Count == 2 && Voices(instance).Exists(v => v.StartDsp < 2.18 && v.EndDsp > 2.18),
                "return plays until the exit");
            instance.Volume = 0;
            Tick(instance, 2.19);
            instance.Volume = 1;
            Check(Tick(instance, 2.2) && Voices(instance).Count == 1 &&
                Math.Abs(Voices(instance)[0].Source.timeSamples - 48000) <= 1, "only the exit revives on its boundary");
            Check(Tick(instance, 2.22) && Voices(instance).Count == 1 && Math.Abs(instance.TimelineMilliseconds - 1020) <= 1,
                "stop-only region exits at the end of the planned prefix");
            Check(!Tick(instance, 4.21), "released tail ends without repeating");

            // A parent can seek its child to the same destination as the return.
            Setup(data);
            instance = Start();
            Tick(instance, 1.0);
            instance.JumpAt(1.2, 0);
            Check(Tick(instance, 1.19) && Voices(instance).Exists(v => v.Placement == 1 && v.StartDsp > 1.6),
                "unrelated jump to the same destination keeps full lookahead");
            instance.Stop(true);
        }

        static void MixedStreamReturn()
        {
            var data = FmodJson.Deserialize(@"{
                ""clips"":[{""samples"":48000,""rate"":48000},{""samples"":48000,""rate"":48000,""stream"":true}],
                ""snapshots"":[{""path"":""snapshot:/Test""}],
                ""instruments"":[{""kind"":0,""clip"":0,""probability"":100},
                    {""kind"":0,""clip"":1,""probability"":100},
                    {""kind"":4,""clip"":-1,""snapshot"":0,""probability"":100,""intensity"":100}],
                ""events"":[{""path"":""event:/Mixed"",""snapshot"":-1,""length"":48000,
                    ""placements"":[{""instrument"":0,""length"":48000},
                        {""instrument"":1,""start"":36000,""length"":12000}],
                    ""transitions"":[{""start"":24000,""end"":24000,""destination"":0,""chance"":100,
                        ""stopping"":true,""invertStopping"":true}]}]
            }");
            Setup(data);
            var instance = Start();
            Tick(instance, 0.25);
            instance.Stop(false);
            Check(Tick(instance, 0.55) && Math.Abs(instance.TimelineMilliseconds - 550) <= 1,
                "an unrelated stream cannot commit a resident return");
            instance.Stop(true);

            var placements = data.events[0].placements;
            placements[0].instrument = 1;
            placements[1].instrument = 2;
            placements[1].start = 9600;
            placements[1].length = 38400;
            Setup(data);
            instance = Start();
            Check(Tick(instance, 0.25) && FmodRuntime.Snapshots.Count == 1,
                "a queued stream return cannot remove a live snapshot early");
            instance.Stop(true);
        }

        static void ShortStreamReturn()
        {
            // A short loop must still decide on each edge, even when multiple
            // turns would fit in the normal planning window.
            var data = FmodJson.Deserialize(@"{
                ""clips"":[{""samples"":48000,""rate"":48000,""stream"":true}],
                ""instruments"":[{""kind"":0,""clip"":0,""probability"":100}],
                ""events"":[{""path"":""event:/Short"",""snapshot"":-1,""length"":48000,
                    ""markers"":[{""name"":""half"",""position"":1200}],
                    ""placements"":[{""instrument"":0,""length"":48000}],
                    ""transitions"":[{""start"":2400,""end"":2400,""destination"":0,""chance"":100,
                        ""stopping"":true,""invertStopping"":true}]}]
            }");
            Setup(data);
            var instance = Start();
            Tick(instance, 0.01);
            instance.Stop(false);
            Check(Tick(instance, 0.46) && Math.Abs(instance.TimelineMilliseconds - 460) <= 1,
                "a 10 ms stop cancels all upcoming short returns");
            instance.Stop(true);

            Setup(data);
            instance = Start();
            int markers = 0;
            instance.Callback = delegate { markers++; return 0; };
            instance.CallbackMask = FmodNative.CB_TIMELINE_MARKER;
            for (int turn = 7; turn <= 16; turn++)
            {
                Check(Tick(instance, turn * 0.05 + 0.005) && Math.Abs(instance.TimelineMilliseconds - 5) <= 1,
                    "short return cursor on turn " + turn);
                Check(markers == turn, "one marker per short turn " + turn);
            }
            instance.Stop(true);
        }

        static void StreamReturnVoices()
        {
            var data = FmodJson.Deserialize(@"{
                ""clips"":[{""samples"":144000,""rate"":48000,""stream"":true}],
                ""instruments"":[{""kind"":0,""clip"":0,""maxVoices"":1,""probability"":100}],
                ""events"":[{""path"":""event:/Voices"",""snapshot"":-1,""length"":144000,
                    ""placements"":[{""instrument"":0,""length"":96000}],
                    ""transitions"":[{""start"":96000,""end"":96000,""destination"":0,""chance"":100,
                        ""stopping"":true,""invertStopping"":true}]}]
            }");
            Setup(data);
            var instance = Start();
            Tick(instance, 1.6);
            Check(Tick(instance, 2.05) && Voices(instance).Count == 1 &&
                Math.Abs(Voices(instance)[0].Source.timeSamples - 2400) <= 1,
                "a single-voice return reuses the slot after the outgoing voice ends");
            instance.Stop(true);

            data.instruments[0].maxVoices = 0;
            data.events[0].placements[0].length = 144000;
            var transition = data.events[0].transitions[0];
            transition.destination = 24000;
            transition.fadeIn = transition.fadeOut = 48000;
            Setup(data);
            instance = Start();
            Check(Tick(instance, 1.56) && Voices(instance).Count == 2, "stream return queued before mute");
            instance.Volume = 0;
            Check(Tick(instance, 1.60) && Voices(instance).Count == 0, "muted streams release both voices");
            instance.Volume = 1;
            Check(Tick(instance, 1.65) && Voices(instance).Count == 2, "restore both sides of the queued return");
            Check(Voices(instance).Exists(v => v.StartDsp <= 1.65 && Math.Abs(v.Source.timeSamples - 79200) <= 1 &&
                v.FadeOutStart == 2 && v.FadeOutEnd == 3), "outgoing stream resumes at the current sample");
            Check(Voices(instance).Exists(v => v.StartDsp == 2 && v.Source.timeSamples == 24000 &&
                v.FadeInEnd == 3), "incoming stream keeps its scheduled sample and fade");
            instance.Stop(false);
            Check(Tick(instance, 3.05) && Voices(instance).Count == 1, "only the incoming stream survives its fade");
            instance.Stop(true);

            foreach (double restore in new[] { 2.01, 2.0, 2.99, 2.75 })
            {
                Setup(data);
                instance = Start();
                Tick(instance, 1.56);
                instance.Volume = 0;
                Check(Tick(instance, 1.99) && Voices(instance).Count == 0, "mute before the crossfade");
                instance.Volume = 1;
                Check(Tick(instance, restore) && Voices(instance).Count == 2, "restore across the edge at " + restore);
                Check(Voices(instance).Exists(v => v.FadeOutEnd == 3 &&
                    Math.Abs(v.Source.timeSamples - restore * 48000) <= 1 &&
                    Math.Abs(v.Source.volume - (3 - restore)) < 0.002), "outgoing sample and fade at " + restore);
                Check(Voices(instance).Exists(v => v.FadeInEnd == 3 &&
                    Math.Abs(v.Source.timeSamples - (restore - 1.5) * 48000) <= 1 &&
                    Math.Abs(v.Source.volume - (restore - 2)) < 0.002), "incoming sample and fade at " + restore);
                instance.Stop(true);
            }

            // Recycle during the fade. Reviving the next event must not bring
            // the previous return's overlapping occurrence back with it.
            instance.Reset(FmodRuntime.Events[0]);
            instance.StartAt(2.75, 0);
            instance.Volume = 0;
            Tick(instance, 2.8);
            instance.Volume = 1;
            Check(Tick(instance, 2.85) && Voices(instance).Count == 1 &&
                Math.Abs(Voices(instance)[0].Source.timeSamples - 4800) <= 1, "reused instance has no old fade");
            instance.Stop(true);

            // The outgoing clip expires before its nominal fade deadline.
            data.clips[0].samples = 105600;
            Setup(data);
            instance = Start();
            Tick(instance, 1.56);
            instance.Volume = 0;
            Tick(instance, 1.99);
            instance.Volume = 1;
            Check(Tick(instance, 2.10) && Voices(instance).Exists(v => v.FadeOutEnd == 3 &&
                v.EndDsp <= 2.25 + 1e-6), "short outgoing clip retains its natural deadline");
            instance.Volume = 0;
            Tick(instance, 2.12);
            instance.Volume = 1;
            Check(Tick(instance, 2.3) && Voices(instance).Count == 1 && Voices(instance)[0].FadeInEnd == 3,
                "expired outgoing clip cannot restart");
            instance.Stop(true);
        }

        static void DelayedStreamReturn()
        {
            var data = FmodJson.Deserialize(@"{
                ""clips"":[{""samples"":144000,""rate"":48000,""stream"":true},
                    {""samples"":2400,""rate"":48000,""stream"":true}],
                ""instruments"":[{""kind"":0,""clip"":0,""probability"":100},
                    {""kind"":0,""clip"":1,""probability"":100,""delayMin"":0.0625,""delayMax"":0.0625}],
                ""events"":[{""path"":""event:/Delayed"",""snapshot"":-1,""length"":144000,
                    ""placements"":[{""instrument"":0,""length"":144000},
                        {""instrument"":1,""start"":90000,""length"":6000}],
                    ""transitions"":[{""start"":96000,""end"":96000,""destination"":24000,""chance"":100,
                        ""stopping"":true,""invertStopping"":true}]}]
            }");
            foreach (float minimum in new[] { 0.0625f, 0.03125f })
            {
                data.instruments[1].delayMin = minimum;
                Setup(data);
                var instance = Start();
                Tick(instance, 1.56);
                var original = Voices(instance).Find(v => v.Placement == 1);
                Check(original != null && original.StartDsp >= 1.875 + minimum && original.StartDsp <= 1.9375,
                    "delayed stream scheduled");
                double onset = original.StartDsp;
                instance.Volume = 0;
                Tick(instance, 1.60);
                instance.Volume = 1;
                Tick(instance, 1.75);
                var restored = Voices(instance).Find(v => v.Placement == 1);
                Check(restored != null && restored.StartDsp == onset && restored.Source.timeSamples == 0,
                    "expected delayed onset " + onset + ", got " + (restored == null ? "no voice" : restored.StartDsp.ToString()));
                instance.Volume = 0;
                Tick(instance, onset + 0.005);
                instance.Volume = 1;
                Tick(instance, onset + 0.01);
                Check(Voices(instance).Exists(v => v.Placement == 1 && Math.Abs(v.Source.timeSamples - 480) <= 1),
                    "elapsed stream samples exclude the start delay");
                instance.Stop(true);
            }
        }

        static void PausedStreamReturn(float delayMin, float delayMax, bool repeatPause, bool seek)
        {
            var data = FmodJson.Deserialize(@"{
                ""clips"":[{""samples"":144000,""rate"":48000,""stream"":true}],
                ""instruments"":[{""kind"":0,""clip"":0,""probability"":100}],
                ""events"":[{""path"":""event:/PausedReturn"",""snapshot"":-1,""length"":144000,
                    ""placements"":[{""instrument"":0,""length"":144000}],
                    ""transitions"":[{""start"":96000,""end"":96000,""destination"":24000,
                        ""chance"":100,""stopping"":true,""invertStopping"":true}]}]
            }");
            data.instruments[0].delayMin = delayMin;
            data.instruments[0].delayMax = delayMax;
            Setup(data);
            var instance = Start();
            double delay = Voices(instance)[0].StartDsp;
            instance.SetPaused(true);
            Tick(instance, seek ? 1.25 : 1.50);
            if (seek) instance.Seek(1500);
            instance.SetPaused(false);
            Tick(instance, 1.75);
            if (seek) delay = Voices(instance)[0].StartDsp - 1.75;
            Check(delay >= delayMin - 1e-6 && delay <= delayMax + 1e-6, "stream start delay in range");
            double resumed = (1.5 - (seek ? 0 : delay)) * 48000;
            Check(Math.Abs(Voices(instance)[0].Source.timeSamples - resumed) <= 1,
                "expected resume sample " + resumed + ", got " + Voices(instance)[0].Source.timeSamples);
            Tick(instance, 1.81);
            double extraPause = 0;
            if (repeatPause)
            {
                instance.SetPaused(true);
                Tick(instance, 1.82);
                instance.SetPaused(false);
                extraPause = 0.1;
                Tick(instance, 1.82 + extraPause);
                Check(Voices(instance).Exists(v => v.StartDsp <= 1.92 + 1e-6 &&
                    Math.Abs(v.Source.timeSamples - (1.57 - delay) * 48000) <= 1),
                    "second pause keeps the live occurrence's offset");
            }
            instance.Volume = 0;
            Tick(instance, 1.85 + extraPause);
            instance.Volume = 1;
            double now = 2.00 + extraPause;
            Tick(instance, now);
            var current = Voices(instance).Find(v => v.StartDsp <= now);
            double expected = (1.75 - delay) * 48000;
            Check(current != null && Math.Abs(current.Source.timeSamples - expected) <= 1,
                "paused stream expected " + expected + ", got " +
                (current == null ? "no voice" : current.Source.timeSamples.ToString()));
            Check(Math.Abs(current.EndDsp - (2.25 + extraPause)) < 1e-6, "paused return deadline");
            instance.Stop(true);
        }

        static void PendingStreamDelay(float minimum, bool seek)
        {
            var data = FmodJson.Deserialize(@"{
                ""clips"":[{""samples"":144000,""rate"":48000,""stream"":true}],
                ""instruments"":[{""kind"":0,""clip"":0,""probability"":100,""delayMax"":0.0625}],
                ""events"":[{""path"":""event:/PendingReturn"",""snapshot"":-1,""length"":144000,
                    ""placements"":[{""instrument"":0,""length"":144000}],
                    ""transitions"":[{""start"":96000,""end"":96000,""destination"":24000,
                        ""chance"":100,""stopping"":true,""invertStopping"":true}]}]
            }");
            data.instruments[0].delayMin = minimum;
            Setup(data);
            AudioSettings.dspTime = 10;
            var instance = Start(10);
            double onset = Voices(instance)[0].StartDsp + 0.25;
            instance.SetPaused(true);
            Tick(instance, 10.02);
            instance.SetPaused(true);
            Tick(instance, 10.025);
            if (seek) instance.Seek(500);
            instance.SetPaused(false);
            Tick(instance, 10.27);
            Check(Voices(instance).Count == 1, "resuming before delayed onset keeps the pending voice");
            if (seek)
            {
                onset = Voices(instance)[0].StartDsp;
                Check(onset >= 10.27 + minimum && onset <= 10.3325, "paused seek schedules a fresh onset");
            }
            int initial = seek ? 24000 : 0;
            Check(Math.Abs(Voices(instance)[0].StartDsp - onset) < 1e-6 && Voices(instance)[0].Source.timeSamples == initial,
                "pending delay survives pause at a nonzero clock");
            instance.Volume = 0;
            Tick(instance, 10.271);
            instance.Volume = 1;
            Tick(instance, 10.272);
            Check(Voices(instance).Count == 1 && Math.Abs(Voices(instance)[0].StartDsp - onset) < 1e-6 &&
                Voices(instance)[0].Source.timeSamples == initial, "mute before onset keeps remaining delay");
            instance.Volume = 0;
            Tick(instance, 10.2725);
            instance.SetPaused(true);
            Tick(instance, 10.273);
            instance.Volume = 1;
            instance.SetPaused(false);
            Tick(instance, 10.373);
            onset += 0.1;
            Check(Voices(instance).Count == 1 && Math.Abs(Voices(instance)[0].StartDsp - onset) < 1e-6,
                "second pause keeps the sampled delay");
            instance.Volume = 0;
            Tick(instance, onset - 0.003);
            instance.Volume = 1;
            Tick(instance, onset - 0.002);
            Check(Voices(instance).Count == 1 && Math.Abs(Voices(instance)[0].Source.scheduledStart - onset) < 1e-6,
                "unmuting just before onset schedules the exact remaining delay");
            instance.Volume = 0;
            Tick(instance, onset - 0.001);
            instance.Volume = 1;
            Tick(instance, onset + 0.01);
            Check(Voices(instance).Count == 1 && Math.Abs(Voices(instance)[0].Source.timeSamples - initial - 480) <= 1,
                "restore after onset advances only played samples");
            instance.SetPaused(true);
            Tick(instance, onset + 0.02);
            instance.SetPaused(false);
            Tick(instance, onset + 0.12);
            Check(Voices(instance).Count == 1 && Math.Abs(Voices(instance)[0].Source.timeSamples - initial - 960) <= 1,
                "paused after onset excludes paused time");
            instance.Stop(true);

            // Pause after the timeline wraps but before the incoming audio starts.
            data.events[0].transitions[0].fadeOut = 48000;
            Setup(data);
            AudioSettings.dspTime = 10;
            instance = Start(10);
            Tick(instance, 11.60);
            var incoming = Voices(instance).Find(v => v.StartDsp >= 12);
            Check(incoming != null, "return queued with delay");
            double returned = incoming.StartDsp;
            instance.SetPaused(true);
            Tick(instance, 12.01);
            instance.SetPaused(false);
            Tick(instance, 12.11);
            Check(Voices(instance).Count == 1 && Math.Abs(Voices(instance)[0].Source.scheduledStart - returned - 0.1) < 1e-6 &&
                Voices(instance)[0].Source.timeSamples == 24000, "returned occurrence retains its offset and pending onset");
            instance.Stop(true);
        }

        static void SkippedStreamReturn(float delay, bool changeOdds)
        {
            var data = FmodJson.Deserialize(@"{
                ""clips"":[{""samples"":144000,""rate"":48000,""stream"":true}],
                ""instruments"":[{""kind"":0,""clip"":0,""probability"":100}],
                ""events"":[{""path"":""event:/SkippedReturn"",""snapshot"":-1,""length"":144000,
                    ""placements"":[{""instrument"":0,""length"":144000}],
                    ""transitions"":[{""start"":96000,""end"":96000,""destination"":24000,
                        ""chance"":100,""stopping"":true,""invertStopping"":true}]}]
            }");
            var instrument = data.instruments[0];
            instrument.delayMin = instrument.delayMax = delay;
            Setup(data);
            var instance = Start();
            Check(Voices(instance).Count == 1, "first occurrence started");
            instrument.probability = 0;
            Tick(instance, 1.60);
            Check(Tick(instance, 2.10) && Voices(instance).Count == 0, "return failed its probability roll");
            instance.SetPaused(true);
            Tick(instance, 2.15);
            if (changeOdds) instrument.probability = 100;
            instance.SetPaused(false);
            Check(Tick(instance, 2.25) && Voices(instance).Count == 0,
                "resume cannot resurrect a skipped stream, delay " + delay + ", changed odds " + changeOdds);
            instance.Volume = 0;
            Tick(instance, 2.30);
            instance.Volume = 1;
            Check(Tick(instance, 2.35) && Voices(instance).Count == 0, "revival cannot retry a skipped stream");
            instrument.probability = 100;
            Check(Tick(instance, 3.30) && Voices(instance).Count == 1 &&
                Math.Abs(Voices(instance)[0].StartDsp - (3.60 + delay)) < 1e-6,
                "the next return gets a fresh selection and delay");
            instance.SetPaused(true);
            Tick(instance, 3.31);
            instance.SetPaused(false);
            Check(Tick(instance, 3.41) && Voices(instance).Count == 1 &&
                Math.Abs(Voices(instance)[0].StartDsp - (3.70 + delay)) < 1e-6,
                "a queued success does not replace the current silent turn");
            Check(Tick(instance, 3.80) && Voices(instance).Count == 1 &&
                Voices(instance)[0].Source.timeSamples == 24000, "later successful occurrence plays");
            instance.Stop(true);

            // Conversely, a queued failure must not erase the live selection.
            Setup(data);
            instance = Start();
            instrument.probability = 0;
            Tick(instance, 1.60);
            instance.SetPaused(true);
            Tick(instance, 1.65);
            instrument.probability = 100;
            instance.SetPaused(false);
            Check(Tick(instance, 1.75) && Voices(instance).Count == 1 &&
                Math.Abs(Voices(instance)[0].Source.timeSamples - (1.65 - delay) * 48000) <= 1,
                "pause before a skipped return preserves the active voice");
            Check(Tick(instance, 2.20) && Voices(instance).Count == 0, "queued failure is not rolled again");
            instance.Seek(0);
            Check(Voices(instance).Count == 1, "a seek replaces the skipped turn");
            instance.Stop(true);
        }

        static void Main()
        {
            Links();
            Selectors();
            StopConditions();
            StreamReturn(true, 1.51, false);
            StreamReturn(true, 1.56, true);
            StreamReturn(true, 1.75, true);
            StreamReturn(false, 1.95, false);
            ShortStreamReturn();
            StreamReturnVoices();
            DelayedStreamReturn();
            SkippedStreamReturn(0, false);
            SkippedStreamReturn(0, true);
            SkippedStreamReturn(0.0625f, false);
            SkippedStreamReturn(0.0625f, true);
            PendingStreamDelay(0.0625f, false);
            PendingStreamDelay(0.03125f, false);
            PendingStreamDelay(0.03125f, true);
            PausedStreamReturn(0.0625f, 0.0625f, false, false);
            PausedStreamReturn(0.03125f, 0.0625f, true, false);
            PausedStreamReturn(0.03125f, 0.0625f, true, true);
            PausedStreamReturn(0, 0, true, false);
            StreamReturnIntoExit();
            MixedStreamReturn();
            RangeConditions();
            ShortClips();
            AutomatedPitch();
            SheetLoops();
            Console.WriteLine("SELECTOR_PLAYBACK_OK");
        }
    }
}

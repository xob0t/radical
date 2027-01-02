using System;
using System.Reflection;

namespace Radical.Fmod
{
    static class SelectorEstimates
    {
        const BindingFlags Helpers = BindingFlags.NonPublic | BindingFlags.Static;

        static void Check(bool ok, string label)
        {
            if (!ok) throw new Exception(label);
        }

        static float Headroom(FmodData data)
        {
            return (float)typeof(FmodRuntime).GetMethod("ComputeVoiceHeadroom", Helpers)
                .Invoke(null, new object[] { data });
        }

        static FmodEvent Inspect(FmodData data)
        {
            FmodRuntime.Data = data;
            var ev = new FmodEvent { Data = data.events[0] };
            FmodRuntime.EnsureEventCapabilities(ev);
            return ev;
        }

        static void Main()
        {
            var data = FmodJson.Deserialize(@"{
                ""clips"":[{""channels"":2,""stream"":true},{""channels"":1,""stream"":true}],
                ""instruments"":[
                    {""kind"":1,""clip"":-1,""children"":[1]},
                    {""kind"":1,""clip"":-1,""children"":[2]},
                    {""clip"":0,""volume"":6},
                    {""clip"":0,""volume"":4},
                    {""clip"":1,""volume"":8},
                    {""kind"":1,""clip"":-1,""children"":[],""volume"":24}],
                ""events"":[{""placements"":[{""instrument"":0}]}]
            }");
            Check(Headroom(data) == 2, "a +6 dB grandchild needs 2x headroom");
            Check(Inspect(data).AllPlacementsStream, "nested stream");
            var inst = data.instruments;
            var ev = data.events[0];
            ev.placements = new[] { new FmodPlacementData { instrument = 3 }, ev.placements[0] };
            Check(FmodRuntime.GetPlacementOrder(Inspect(data))[0] == 1, "nested +6 precedes direct +4");

            inst[0].volume = -2;
            inst[1].volume = 1;
            inst[1].children = new[] { 4, 2 };
            inst[1].shuffle = true;
            inst[1].weights = new[] { 100f, 0.1f };
            // Stereo is +5 after the parent gains. Mono is just below +4 after panning.
            Check(FmodRuntime.GetPlacementOrder(Inspect(data))[0] == 1, "rare stereo branch still counts");
            Check(Inspect(data).AllPlacementsStream, "every choice streams");
            var lastPick = (System.Collections.IDictionary)typeof(FmodRuntime).GetField("lastPick", Helpers).GetValue(null);
            Check(!lastPick.Contains(inst[1]), "estimates leave weighted shuffle untouched");
            inst[1].shuffle = false;
            data.clips[1].stream = false;
            Check(!Inspect(data).AllPlacementsStream, "mixed nested streams");
            Check(FmodRuntime.Pick(inst[1]) == 4, "estimates leave the sequence at its first choice");
            inst[1].children = new[] { 4 };
            Check(FmodRuntime.GetPlacementOrder(Inspect(data))[0] == 0, "nested mono centre correction");

            foreach (int branch in new[] { 5, -1, 99, 0 })
            {
                inst[1].children = new[] { branch, branch, 2 };
                var result = Inspect(data);
                Check(!result.AllPlacementsStream, "empty or invalid choice is not a stream");
                Check(Headroom(data) == 2 && FmodRuntime.GetPlacementOrder(result)[0] == 1,
                      "silence contributes no gain and does not hide a valid sibling");
            }

            int limit = FmodRuntime.MaxSelectorDepth;
            data.instruments = new FmodInstrumentData[limit + 2];
            for (int i = 0; i <= limit; i++)
                data.instruments[i] = new FmodInstrumentData { kind = 1, clip = -1, children = new[] { i + 1 } };
            data.instruments[limit + 1] = inst[2];
            ev.placements = new[] { new FmodPlacementData { instrument = 1 } };
            Check(Headroom(data) == 2 && Inspect(data).AllPlacementsStream, "last playable selector depth");
            ev.placements[0].instrument = 0;
            Check(Headroom(data) == 1 && !Inspect(data).AllPlacementsStream, "beyond playback depth");
            Console.WriteLine("SELECTOR_ESTIMATES_OK");
        }
    }
}

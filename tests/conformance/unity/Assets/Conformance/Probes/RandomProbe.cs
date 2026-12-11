// UnityEngine.Random: the sequences after InitState, for each generator call, and a saved and restored state.
// Cases (Conf.Case): "default" logs value, Range (int, float), onUnitSphere, the edge ranges and the state; "shapes"
// logs insideUnitCircle, insideUnitSphere and rotation.
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("random")]
    public class RandomProbe : Probe
    {
        protected override void Step()
        {
            int[] seeds = { 0, 1, 42, -7, 123456789 };
            foreach (int seed in seeds)
            {
                Random.InitState(seed);
                Conf.Line("seed " + seed);
                for (int i = 0; i < 8; i++)
                {
                    // Every generator runs in both cases, so the sequence is the same; each case logs its own.
                    float value = Random.value;
                    int i100 = Random.Range(0, 100), neg = Random.Range(-50, 50);
                    float f = Random.Range(-1f, 1f);
                    Vector2 circle = Random.insideUnitCircle;
                    Vector3 sphere = Random.onUnitSphere, inSphere = Random.insideUnitSphere;
                    Quaternion rot = Random.rotation;
                    Conf.Begin("r");
                    if (Conf.Case == "shapes")
                    {
                        Conf.Add("circle", Conf.V(circle));
                        Conf.Add("inSphere", Conf.V(inSphere));
                        Conf.Add("rot", Conf.Q(rot));
                    }
                    else
                    {
                        Conf.Add("value", Conf.F(value));
                        Conf.Add("int", i100);
                        Conf.Add("neg", neg);
                        Conf.Add("float", Conf.F(f));
                        Conf.Add("sphere", Conf.V(sphere));
                    }
                    Conf.End();
                }
            }
            // Range edge cases: an empty or reversed int range, a reversed float range.
            Random.InitState(5);
            Conf.Begin("edges");
            Conf.Add("int_empty", Random.Range(3, 3));
            Conf.Add("int_reversed", Random.Range(10, 0));
            Conf.Add("float_reversed", Conf.F(Random.Range(1f, -1f)));
            Conf.End();
            // A saved state replays.
            Random.InitState(99);
            float skip = Random.value;
            Random.State saved = Random.state;
            float a = Random.value;
            Random.state = saved;
            float b = Random.value;
            Conf.Begin("state");
            Conf.Add("a", Conf.F(a));
            Conf.Add("b", Conf.F(b));
            Conf.Add("skip", Conf.F(skip));
            Conf.End();
            Finish();
        }
    }
}

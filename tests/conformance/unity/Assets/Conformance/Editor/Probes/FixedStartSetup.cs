// The fixed-start probe (FixedStartProbe.cs): two inactive objects, T with a script that has FixedUpdate (key t) and
// one that has none (key n), and U with another script with FixedUpdate (key u).
using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class FixedStartSetup
    {
        [ProbeSetup]
        static void Setup(FixedStartProbe probe)
        {
            probe.t = Child(probe.transform, "T");
            probe.t.AddComponent<FixedStartTarget>().key = "t";
            probe.t.AddComponent<FixedStartNoFixed>().key = "n";
            probe.t.SetActive(false);
            probe.u = Child(probe.transform, "U");
            probe.u.AddComponent<FixedStartTarget>().key = "u";
            probe.u.SetActive(false);
        }
    }
}

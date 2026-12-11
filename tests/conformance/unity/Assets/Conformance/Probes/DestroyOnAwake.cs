// The root of the scene DestroyTiming (DestroyTimingProbe.cs, `load` case): its Awake destroys the probe's target.
using UnityEngine;

namespace RadicalConformance
{
    public class DestroyOnAwake : MonoBehaviour
    {
        void Awake()
        {
            if (Conf.Arg("-conf-probe") == "destroy-timing" && DestroyTimingProbe.Target != null)
                DestroyTimingProbe.Kill("a loaded scene's Awake");
        }
    }
}

// The destroy-timing probe's target (DestroyTimingProbe.cs): logs its Start, FixedUpdate, Update, a yield-null
// coroutine, LateUpdate, end-of-frame coroutine, OnDisable and OnDestroy, as "<target or child> <message>", in that
// probe's runs (from the probe's frame 1 on, but OnDisable and OnDestroy always; the child only those two).
using System.Collections;
using UnityEngine;

namespace RadicalConformance
{
    public class DestroyTimingLog : MonoBehaviour
    {
        static int s_on = -1;

        static bool On
        {
            get
            {
                if (s_on < 0) s_on = Conf.Arg("-conf-probe") == "destroy-timing" ? 1 : 0;
                return s_on == 1 && !Conf.Done;
            }
        }

        void Log(string what)
        {
            // The child's per-frame lines are left out: its order against the target's depends on their instance IDs,
            // which change between player builds.
            bool always = what == "disable" || what == "destroy";
            if (!always && gameObject.name == "Child") return;
            if (On && (DestroyTimingProbe.Logging || always)) Conf.Line(gameObject.name.ToLowerInvariant() + " " + what);
        }

        void OnEnable()
        {
            StartCoroutine(Ticker());
            StartCoroutine(EndOfFrame());
        }

        IEnumerator Ticker()
        {
            for (;;)
            {
                yield return null;
                Log("coroutine");
            }
        }

        IEnumerator EndOfFrame()
        {
            for (;;)
            {
                yield return new WaitForEndOfFrame();
                Log("eof");
            }
        }

        void Start() { Log("start"); }
        void FixedUpdate() { Log("fixed"); }
        void Update() { Log("update"); }
        void LateUpdate() { Log("late"); }
        void OnDisable() { Log("disable"); }
        void OnDestroy() { Log("destroy"); }
    }
}

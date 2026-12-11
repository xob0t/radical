// When Object.Destroy takes effect: the probe destroys its child Target (DestroyTimingLog.cs, which logs its own
// messages) from one place per case, and marks each pass of frames 0-4: "frame N" (its Update), "fixed N" (each
// FixedUpdate step), "coroutine N" (a yield-null coroutine), "late N" and "eof N" (WaitForEndOfFrame). The target starts
// inactive and the probe activates it in its Start, after starting its own coroutines, so the probe's scripts and
// coroutines come first in every pass (no [DefaultExecutionOrder]: Radical doesn't read it yet). The target's own lines
// start at frame 1, except OnDisable and OnDestroy: when its first Start and FixedUpdate run in frame 0 is another
// behaviour. "gone" is logged at the first marker after which `target == null`.
// Cases:
//   update     Destroy(target) from Update, frame 1
//   late       from LateUpdate, frame 1
//   coroutine  from a yield-null coroutine, frame 1
//   fixed      from the first FixedUpdate step of frame 1 (25 fps: two steps a frame)
//   start      from the probe's Start (the frame-start pass that also starts the target)
//   load       an additive LoadScene("DestroyTiming") from Update, frame 1: its root's Awake destroys the target
//              (DestroyOnAwake.cs), in the next frame's scene-load pass
//   timed      Destroy(target, 0.03) from Update, frame 1 (50 fps: due a frame and a half later)
//   component  Destroy(the target's script) from Update, frame 1
// The target has a child with the same logger ("child ..."). Right after each Destroy call: whether the target reads
// null, its activeSelf and activeInHierarchy, and its script's and the child's enabled and isActiveAndEnabled.
using System.Collections;
using UnityEngine;
using UnityEngine.SceneManagement;

namespace RadicalConformance
{
    [ConformanceProbe("destroy-timing")]
    public class DestroyTimingProbe : Probe
    {
        public GameObject target;
        public static GameObject Target;
        public static bool Logging;
        bool m_gone;
        int m_step;

        public override int Frames { get { return 6; } }

        void Awake()
        {
            Target = target;
        }

        void Mark(string what)
        {
            if (Frame > 4 || Conf.Done) return;
            Conf.Line(what);
            bool gone = Conf.Case == "component" ? target.GetComponent<DestroyTimingLog>() == null : target == null;
            if (!m_gone && gone)
            {
                m_gone = true;
                Conf.Line("gone");
            }
        }

        public static void Kill(string from, float delay = 0f)
        {
            Conf.Line("destroy from " + from);
            DestroyTimingLog script = Target.GetComponent<DestroyTimingLog>();
            DestroyTimingLog child = Target.transform.GetChild(0).GetComponent<DestroyTimingLog>();
            if (Conf.Case == "component") Destroy(script);
            else if (delay > 0f) Destroy(Target, delay);
            else Destroy(Target);
            Conf.Begin("after destroy");
            Conf.Add("null", Conf.B(Target == null));
            Conf.Add("activeSelf", Conf.B(Target.activeSelf));
            Conf.Add("activeInHierarchy", Conf.B(Target.activeInHierarchy));
            Conf.Add("script_null", Conf.B(script == null));
            Conf.Add("enabled", Conf.B(script.enabled));
            Conf.Add("isActiveAndEnabled", Conf.B(script.isActiveAndEnabled));
            Conf.Add("child_enabled", Conf.B(child.enabled));
            Conf.Add("child_isActiveAndEnabled", Conf.B(child.isActiveAndEnabled));
            Conf.End();
        }

        void Start()
        {
            StartCoroutine(EndOfFrame());
            StartCoroutine(Ticker());
            target.SetActive(true);
            if (Conf.Case == "start") Kill("Start");
        }

        IEnumerator Ticker()
        {
            for (;;)
            {
                yield return null;
                Mark("coroutine " + Frame);
                if (Frame == 1 && Conf.Case == "coroutine") Kill("coroutine");
            }
        }

        IEnumerator EndOfFrame()
        {
            for (;;)
            {
                yield return new WaitForEndOfFrame();
                Mark("eof " + Frame);
            }
        }

        protected override void Step()
        {
            m_step = 0;
            Logging = Frame >= 1;
            Mark("frame " + Frame);
            if (Frame == 1)
            {
                if (Conf.Case == "update" || Conf.Case == "component") Kill("Update");
                else if (Conf.Case == "timed") Kill("Update", 0.03f);
                else if (Conf.Case == "load")
                {
                    Conf.Line("load DestroyTiming additive");
                    SceneManager.LoadScene("DestroyTiming", LoadSceneMode.Additive);
                }
            }
            if (Frame == 4) Finish();
        }

        void FixedUpdate()
        {
            // Frame is the last Update's: the steps before frame N's Update are logged as frame N.
            Logging = Frame + 1 >= 1;
            Mark("fixed " + (Frame + 1) + "." + m_step++);
            if (Frame + 1 == 1 && m_step == 1 && Conf.Case == "fixed") Kill("FixedUpdate");
        }

        void LateUpdate()
        {
            Mark("late " + Frame);
            if (Frame == 1 && Conf.Case == "late") Kill("LateUpdate");
        }
    }
}

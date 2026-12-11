// When a script enabled outside the frame's Start passes gets its Start: Unity's delayed-call passes run pending Starts
// at frame start, after each FixedUpdate step's physics and after Update, but a script can be enabled after one of
// them and reach a FixedUpdate, Update or LateUpdate pass before the next (FixedStartLog.cs logs the scripts). The
// probe was enabled before them, so it comes first in each pass: its "fixed F.S" (step S of frame F), "wait F.S" (its
// WaitForFixedUpdate coroutine, after the step's Start pass), "frame F" (Update), "coroutine F" (a yield-null coroutine,
// after the Start pass after Update) and "late F" lines separate the passes. The frame rate is 25 (two fixed steps a
// frame) unless the case's file says otherwise. In each case T (scripts t, with FixedUpdate, and n, without) and then U
// (u, with FixedUpdate) are activated once, after the probe's Update of frame 1 (its FixedUpdate steps and the
// PlayerLoop systems count frames from its Update, so "fixed 1.0" is the next frame's first step) or in it:
//   fixed       from the probe's FixedUpdate in step 0 (the scripts join the FixedUpdate list during its pass)
//   wait        from the WaitForFixedUpdate coroutine after step 0 (step 1 comes before any Start pass)
//   wait-last   from the WaitForFixedUpdate coroutine after the frame's last step (Update comes next)
//   steps       as `wait`, at 10 fps (five steps a frame)
//   update      from the probe's Update
//   coroutine   from the yield-null coroutine (LateUpdate comes before the next Start pass)
//   late        from the probe's LateUpdate
//   loop-fixed  from a PlayerLoop system at the start of FixedUpdate, before step 0's FixedUpdate scripts
//   loop-early  from a PlayerLoop system at the end of EarlyUpdate, after the frame-start Start pass
using System.Collections;
using UnityEngine;
using UnityEngine.LowLevel;

namespace RadicalConformance
{
    [ConformanceProbe("fixed-start")]
    public class FixedStartProbe : Probe
    {
        public GameObject t, u;
        public static bool Logging;
        static FixedStartProbe s_probe;
        int m_step, m_stepFrame = -2, m_lastSteps;
        bool m_done;

        public override int Frames { get { return 5; } }

        void Awake()
        {
            s_probe = this;
            if (Conf.Case == "loop-fixed") Insert(typeof(UnityEngine.PlayerLoop.FixedUpdate), true);
            if (Conf.Case == "loop-early") Insert(typeof(UnityEngine.PlayerLoop.EarlyUpdate), false);
        }

        // A system of the probe's own, first or last among `phase`'s subsystems.
        static void Insert(System.Type phase, bool first)
        {
            PlayerLoopSystem root = PlayerLoop.GetCurrentPlayerLoop();
            for (int i = 0; i < root.subSystemList.Length; i++)
            {
                if (root.subSystemList[i].type != phase) continue;
                var subs = new System.Collections.Generic.List<PlayerLoopSystem>(root.subSystemList[i].subSystemList);
                var mine = new PlayerLoopSystem { type = typeof(FixedStartProbe), updateDelegate = FromLoop };
                if (first) subs.Insert(0, mine);
                else subs.Add(mine);
                root.subSystemList[i].subSystemList = subs.ToArray();
            }
            PlayerLoop.SetPlayerLoop(root);
        }

        static void FromLoop()
        {
            if (s_probe != null && s_probe.Frame == 1) s_probe.Activate("loop");
        }

        void Activate(string from)
        {
            if (m_done) return;
            m_done = true;
            Conf.Line("activate from " + from);
            t.SetActive(true);
            u.SetActive(true);
        }

        void Start()
        {
            Logging = true;
            StartCoroutine(Waits());
            StartCoroutine(Nulls());
        }

        // The step of the current frame: counted from 0 again in each frame's first FixedUpdate.
        void FixedUpdate()
        {
            if (m_stepFrame != Frame) { m_stepFrame = Frame; m_step = 0; }
            else m_step++;
            if (Frame > 3) return;
            Conf.Line("fixed " + Frame + "." + m_step);
            if (Conf.Case == "fixed" && Frame == 1 && m_step == 0) Activate("FixedUpdate");
        }

        IEnumerator Waits()
        {
            var wait = new WaitForFixedUpdate();
            for (;;)
            {
                yield return wait;
                if (Frame > 3) continue;
                Conf.Line("wait " + Frame + "." + m_step);
                if (Frame != 1) continue;
                if ((Conf.Case == "wait" || Conf.Case == "steps") && m_step == 0) Activate("WaitForFixedUpdate");
                // The frame's last step: at 25 fps a frame has two steps.
                if (Conf.Case == "wait-last" && m_step == 1) Activate("WaitForFixedUpdate");
            }
        }

        IEnumerator Nulls()
        {
            for (;;)
            {
                yield return null;
                if (Frame > 3) continue;
                Conf.Line("coroutine " + Frame);
                if (Conf.Case == "coroutine" && Frame == 1) Activate("coroutine");
            }
        }

        protected override void Step()
        {
            if (Frame <= 3) Conf.Line("frame " + Frame);
            if (Conf.Case == "update" && Frame == 1) Activate("Update");
            if (Frame == 4) { Logging = false; Finish(); }
        }

        void LateUpdate()
        {
            if (Frame > 3) return;
            Conf.Line("late " + Frame);
            if (Conf.Case == "late" && Frame == 1) Activate("LateUpdate");
        }
    }
}

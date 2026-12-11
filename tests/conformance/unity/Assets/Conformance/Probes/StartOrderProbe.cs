// The order of Awake, OnEnable, Start and the first Update for scripts of equal (default) execution order, across
// root objects, parents and children, siblings, several scripts on one GameObject and prefab instances
// (StartOrderLog.cs logs; ConformanceBuild.OrderTree builds the hierarchy). The probe runs first in each frame
// ([DefaultExecutionOrder(-500)]), so its "frame N", "coroutine N" (a yield-null coroutine, after Update) and "late N"
// lines separate the frames and the passes in them.
// Cases:
//   initial         the first scene's own tree (at its root), woken by the player's start
//   load            SceneManager.LoadScene("StartOrder") (the same tree in a scene of its own), the runner and the
//                   probe kept
//   additive        LoadScene("StartOrder", Additive)
//   activate        two inactive trees under the probe, activated from Update in reverse order (Late2, then Late1)
//   instantiate     the prefab instantiated twice from Update, under I2, then under I1
//   clone-activate  the inactive tree Late1 instantiated under I1 (nothing wakes), then activated the next frame
//   random-seed     not a run: logs Random.value before any InitState (it differs per launch in Unity)
//   reenable        Late1 activated; the next frame f00's script disabled and enabled again, and f05's GameObject
//                   deactivated and activated again (the Update order after: does a re-enabled script move to the end?)
//   activate-fixed  Late2 activated from FixedUpdate (the frame 1's first step; "fixed N" lines mark each step)
//   ids             not a run: activate and clone-activate together, with each script's instance ID at its Awake
using System.Collections;
using UnityEngine;
using UnityEngine.SceneManagement;

namespace RadicalConformance
{
    [DefaultExecutionOrder(-500)]
    public class StartOrderProbe : Probe
    {
        public GameObject prefab;
        public GameObject late1, late2;
        public Transform inst1, inst2;
        GameObject m_clone;

        public override int Frames { get { return 8; } }

        void Awake()
        {
            if (Conf.Case == "random-seed") Conf.Line("random " + Conf.F(Random.value));
        }

        protected override void Step()
        {
            Conf.Line("frame " + Frame);
            if (Frame == 1)
            {
                switch (Conf.Case)
                {
                    case "load":
                        transform.SetParent(null, false);
                        DontDestroyOnLoad(gameObject);
                        DontDestroyOnLoad(Runner.Instance.gameObject);
                        Conf.Line("load StartOrder");
                        SceneManager.LoadScene("StartOrder");
                        break;
                    case "additive":
                        Conf.Line("load StartOrder additive");
                        SceneManager.LoadScene("StartOrder", LoadSceneMode.Additive);
                        break;
                    case "activate":
                        Conf.Line("activate Late2");
                        late2.SetActive(true);
                        Conf.Line("activate Late1");
                        late1.SetActive(true);
                        break;
                    case "instantiate":
                        Conf.Line("instantiate I2");
                        Instantiate(prefab, inst2);
                        Conf.Line("instantiate I1");
                        Instantiate(prefab, inst1);
                        break;
                    case "ids":
                        m_clone = Instantiate(late1, inst1);
                        late2.SetActive(true);
                        late1.SetActive(true);
                        break;
                    case "reenable":
                        late1.SetActive(true);
                        break;
                    case "clone-activate":
                        Conf.Line("instantiate Late1 in I1");
                        m_clone = Instantiate(late1, inst1);
                        break;
                }
                Conf.Line("frame 1 done");
            }
            if (Frame == 2 && m_clone != null)
            {
                Conf.Line("activate the clone");
                m_clone.SetActive(true);
                Conf.Line("frame 2 done");
            }
            if (Frame == 2 && Conf.Case == "reenable")
            {
                foreach (StartOrderLog log in late1.GetComponentsInChildren<StartOrderLog>())
                {
                    if (log.key == "f00")
                    {
                        Conf.Line("toggle f00");
                        log.enabled = false;
                        log.enabled = true;
                    }
                    if (log.key == "f05")
                    {
                        Conf.Line("toggle f05's GameObject");
                        log.gameObject.SetActive(false);
                        log.gameObject.SetActive(true);
                    }
                }
                Conf.Line("frame 2 done");
            }
            if (Frame == 5) Finish();
        }

        int m_fixedSteps;

        void FixedUpdate()
        {
            if (Frame < 0 || Frame > 2) return;
            Conf.Line("fixed " + Frame);
            if (Frame == 1 && m_fixedSteps++ == 0 && Conf.Case == "activate-fixed")
            {
                Conf.Line("activate Late2");
                late2.SetActive(true);
            }
        }

        IEnumerator Start()
        {
            for (;;)
            {
                yield return null;
                if (Frame >= 0 && Frame <= 3) Conf.Line("coroutine " + Frame);
            }
        }

        // Whether a Start comes before or after the frame's LateUpdate pass.
        void LateUpdate()
        {
            if (Frame >= 0 && Frame <= 3) Conf.Line("late " + Frame);
        }
    }
}

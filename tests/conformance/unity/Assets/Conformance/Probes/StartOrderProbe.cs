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
//   reenable        Late1 activated; the next frame scripts f05 and f00 disabled and enabled again, in that order
//                   (the Update order after: does a re-enabled script move to the end, and skip this frame's Update?)
//   reenable-unstarted  Late1 activated, then before any Start: f20 and f05 disabled and enabled again, f10
//                   disabled (where a re-enabled script's Start goes, and that a disabled one doesn't start)
//   activate-fixed  Late2 activated from FixedUpdate (the frame 1's first step; "fixed N" lines mark each step)
//   async           LoadSceneAsync("StartOrder", Additive), logged from the first frame after its scripts woke
//   director-play   a director played from Update: its activation track turns Dummy on in the DirectorUpdate pass,
//                   not inside Play()
//   anim-event      an Animator enabled from Update: its AnimationEvent turns Evented on in the Animator's update
//                   (both cases also log "eof N" from a WaitForEndOfFrame coroutine: does the Start come before the
//                   frame's end?)
//   anim-event-late anim-event, with the LateUpdate of a script on Evented that has no Start
//   anim-event-disable       anim-event, and a PlayerLoop system at the end of PreLateUpdate (where UniTask's
//                            LastPreLateUpdate runs) turns Evented off again that frame: before the frame's last
//                            delayed-call pass (PostLateUpdate.ScriptRunDelayedDynamicFrameRate), so it doesn't start;
//                            the probe turns it on again from frame 3's Update
//   anim-event-disable-post  the same from a system at the start of PostLateUpdate
//   ids             not a run: activate and clone-activate together, with each script's instance ID at its Awake
using System.Collections;
using UnityEngine;
using UnityEngine.LowLevel;
using UnityEngine.SceneManagement;

namespace RadicalConformance
{
    [DefaultExecutionOrder(-500)]
    [ConformanceProbe("start-order")]
    public class StartOrderProbe : Probe
    {
        public GameObject prefab;
        public GameObject late1, late2;
        public Transform inst1, inst2;
        public UnityEngine.Playables.PlayableDirector director;
        public Animator animated;
        public static int CurrentFrame = -1;
        GameObject m_clone;

        int m_loadedFrame = -1;
        // Set by the first script of a loaded scene to wake (StartOrderLog).
        public static bool SceneWoke;

        public override int Frames { get { return Conf.Case == "async" ? 3000 : 8; } }

        static StartOrderProbe s_probe;
        bool m_loopDisabled;

        void Awake()
        {
            s_probe = this;
            if (Conf.Case == "anim-event-disable") InsertLoop(typeof(UnityEngine.PlayerLoop.PreLateUpdate), false);
            if (Conf.Case == "anim-event-disable-post") InsertLoop(typeof(UnityEngine.PlayerLoop.PostLateUpdate), true);
            if (Conf.Case == "random-seed") Conf.Line("random " + Conf.F(Random.value));
        }

        protected override void Step()
        {
            CurrentFrame = Frame;
            // An async load takes wall-clock time: its frames are logged from the first Update after its scripts woke,
            // counted from there (AsyncOperation.completed isn't used: when it fires is another behaviour).
            if (m_loadedFrame < 0 && SceneWoke) m_loadedFrame = Frame - 1;
            if (Conf.Case != "async" || Frame <= 1) Conf.Line("frame " + Frame);
            else if (m_loadedFrame >= 0) Conf.Line("frame load+" + (Frame - m_loadedFrame));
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
                    case "director-play":
                        Conf.Line("play");
                        director.Play();
                        Conf.Line("played");
                        break;
                    case "anim-event":
                    case "anim-event-late":
                    case "anim-event-disable":
                    case "anim-event-disable-post":
                        Conf.Line("enable animator");
                        animated.enabled = true;
                        break;
                    case "async":
                        Conf.Line("load StartOrder additive async");
                        SceneManager.LoadSceneAsync("StartOrder", LoadSceneMode.Additive);
                        break;
                    case "ids":
                        m_clone = Instantiate(late1, inst1);
                        late2.SetActive(true);
                        late1.SetActive(true);
                        break;
                    case "reenable":
                        late1.SetActive(true);
                        break;
                    case "reenable-unstarted":
                        // Before any of Late1's scripts has started: f20 disabled and enabled again, f10 disabled,
                        // f05 disabled and enabled again.
                        late1.SetActive(true);
                        Toggle("f20", true);
                        Toggle("f10", false);
                        Toggle("f05", true);
                        break;
                    case "clone-activate":
                        Conf.Line("instantiate Late1 in I1");
                        m_clone = Instantiate(late1, inst1);
                        break;
                }
                Conf.Line("frame 1 done");
            }
            if (Frame == 3 && Conf.Case.StartsWith("anim-event-disable"))
            {
                Conf.Line("activate Evented again");
                Evented().SetActive(true);
            }
            if (Frame == 2 && m_clone != null)
            {
                Conf.Line("activate the clone");
                m_clone.SetActive(true);
                Conf.Line("frame 2 done");
            }
            if (Frame == 2 && Conf.Case == "reenable")
            {
                // Scripts picked by key (which GameObject holds a key changes between player builds): f05, then f00.
                StartOrderLog[] logs = late1.GetComponentsInChildren<StartOrderLog>();
                foreach (string key in new[] { "f05", "f00" })
                    foreach (StartOrderLog log in logs)
                        if (log.key == key)
                        {
                            Conf.Line("toggle " + key);
                            log.enabled = false;
                            log.enabled = true;
                        }
                Conf.Line("frame 2 done");
            }
            if (Conf.Case == "async" ? m_loadedFrame >= 0 && Frame == m_loadedFrame + 4 : Frame == 5) Finish();
        }

        int m_fixedSteps;

        void FixedUpdate()
        {
            if (Frame < 0 || Frame > 2 || Conf.Case == "async") return;
            Conf.Line("fixed " + Frame);
            if (Frame == 1 && m_fixedSteps++ == 0 && Conf.Case == "activate-fixed")
            {
                Conf.Line("activate Late2");
                late2.SetActive(true);
            }
        }

        IEnumerator EndOfFrames()
        {
            for (;;)
            {
                yield return new WaitForEndOfFrame();
                if (Frame >= 0 && Frame <= 3) Conf.Line("eof " + Frame);
            }
        }

        GameObject Evented() { return animated.GetComponent<StartOrderEvent>().target; }

        // A system of the probe's own, first or last among `phase`'s subsystems.
        static void InsertLoop(System.Type phase, bool first)
        {
            PlayerLoopSystem root = PlayerLoop.GetCurrentPlayerLoop();
            for (int i = 0; i < root.subSystemList.Length; i++)
            {
                if (root.subSystemList[i].type != phase) continue;
                var subs = new System.Collections.Generic.List<PlayerLoopSystem>(root.subSystemList[i].subSystemList);
                var mine = new PlayerLoopSystem { type = typeof(StartOrderProbe), updateDelegate = FromLoop };
                if (first) subs.Insert(0, mine);
                else subs.Add(mine);
                root.subSystemList[i].subSystemList = subs.ToArray();
            }
            PlayerLoop.SetPlayerLoop(root);
        }

        // Turns Evented off again the first time it finds it on (the frame its AnimationEvent turned it on).
        static void FromLoop()
        {
            if (s_probe == null || s_probe.m_loopDisabled || s_probe.animated == null) return;
            GameObject evented = s_probe.Evented();
            if (!evented.activeSelf) return;
            s_probe.m_loopDisabled = true;
            Conf.Line("loop disable Evented");
            evented.SetActive(false);
        }

        IEnumerator Start()
        {
            if (Conf.Case == "director-play" || Conf.Case.StartsWith("anim-event")) StartCoroutine(EndOfFrames());
            for (;;)
            {
                yield return null;
                if (Frame >= 0 && Frame <= 3 && Conf.Case != "async") Conf.Line("coroutine " + Frame);
            }
        }

        void Toggle(string key, bool again)
        {
            foreach (StartOrderLog log in late1.GetComponentsInChildren<StartOrderLog>())
                if (log.key == key)
                {
                    Conf.Line("disable " + key);
                    log.enabled = false;
                    if (!again) continue;
                    Conf.Line("enable " + key + " again");
                    log.enabled = true;
                }
        }

        // Whether a Start comes before or after the frame's LateUpdate pass.
        void LateUpdate()
        {
            if (Frame >= 0 && Frame <= 3 && Conf.Case != "async") Conf.Line("late " + Frame);
        }
    }
}

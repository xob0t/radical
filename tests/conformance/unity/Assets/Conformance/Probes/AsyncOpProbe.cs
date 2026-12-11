// AsyncOperation.completed, `yield return` on a scene operation, and sceneLoaded/sceneUnloaded, against the loaded
// scene's own Awake, OnEnable, Start, Update, OnDisable and OnDestroy (AsyncOpLog.cs, the root of the scene AsyncOp).
// The probe's scripts were enabled before the loaded scene's, so they come first in each pass: its "update",
// "coroutine" (a yield-null coroutine, after Update) and "late" lines separate the passes. sceneLoaded and sceneUnloaded
// are logged from the load on (Unity reports the first scene's load with an internal mode). Scene operations take wall-clock time, so frames are counted
// from the one where the scene woke (L+n), was unloaded (U+n) or was let through (A+n), never from the request.
// Cases:
//   load    LoadSceneAsync("AsyncOp", Additive) with a `completed` handler and a coroutine that yields the operation;
//           at L+2 another `completed` handler is added to the finished operation
//   unload  load as above, then UnloadSceneAsync(the scene) at L+2, with the same handler and coroutine
//   hold    the load with allowSceneActivation = false, let through two frames after its progress reached 0.9
using System.Collections;
using UnityEngine;
using UnityEngine.SceneManagement;

namespace RadicalConformance
{
    [ConformanceProbe("async-op")]
    public class AsyncOpProbe : Probe
    {
        public static AsyncOperation Current;
        // Set by AsyncOpLog's Awake and OnDisable.
        public static bool Woke, Unloaded;

        string m_tag = "";
        int m_ref = -1;
        int m_holdFrame = -1;
        AsyncOperation m_load;
        bool m_unloading;

        public override int Frames { get { return 3000; } }

        void OnDisable()
        {
            SceneManager.sceneLoaded -= OnLoaded;
            SceneManager.sceneUnloaded -= OnUnloaded;
        }

        void OnLoaded(Scene s, LoadSceneMode mode) { Conf.Line("sceneLoaded " + s.name + " " + mode); }
        void OnUnloaded(Scene s) { Conf.Line("sceneUnloaded " + s.name); }

        static string State(AsyncOperation op)
        {
            return op == null ? "none" : "isDone=" + Conf.B(op.isDone) + " progress=" + Conf.F(op.progress);
        }

        void Start()
        {
            StartCoroutine(Ticker());
        }

        // Where the frame's markers start from: the first of this frame's hooks to see the event that sets m_tag.
        void Track()
        {
            if (Conf.Done) return;
            if (Unloaded && m_tag == "L") { m_tag = "U"; m_ref = Frame; }
            else if (m_ref < 0 && Woke && m_tag == "" && Conf.Case != "hold") { m_tag = "L"; m_ref = Frame; }
        }

        // A marker for frames ref..ref+3 of the current tag.
        void Mark(string pass)
        {
            Track();
            if (m_ref < 0 || Conf.Done) return;
            int n = Frame - m_ref;
            // Once the unload is asked for, nothing is marked until the scene goes (it takes wall-clock time).
            if (m_unloading && m_tag == "L") return;
            if (n >= 0 && n <= 3) Conf.Line(pass + " " + m_tag + "+" + n);
        }

        AsyncOperation Watch(AsyncOperation op, string what)
        {
            Current = op;
            op.completed += o => Conf.Line("completed " + what + " " + State(o));
            StartCoroutine(Yield(op, what));
            return op;
        }

        IEnumerator Yield(AsyncOperation op, string what)
        {
            yield return op;
            Conf.Line("yield resumed " + what + " " + State(op));
        }

        protected override void Step()
        {
            if (Frame == 1)
            {
                SceneManager.sceneLoaded += OnLoaded;
                SceneManager.sceneUnloaded += OnUnloaded;
                Conf.Line("load");
                m_load = Watch(SceneManager.LoadSceneAsync("AsyncOp", LoadSceneMode.Additive), "load");
                if (Conf.Case == "hold") m_load.allowSceneActivation = false;
            }
            if (Conf.Case == "hold" && m_load != null && m_holdFrame < 0 && m_load.progress >= 0.9f)
            {
                m_holdFrame = Frame + 2;
                Conf.Line("held " + State(m_load));
            }
            if (m_holdFrame >= 0 && Frame == m_holdFrame)
            {
                m_ref = Frame;
                m_tag = "A";
                Mark("update");
                Conf.Line("allow");
                m_load.allowSceneActivation = true;
                return;
            }
            Mark("update");
            if (m_tag == "L" && Frame == m_ref + 2)
            {
                if (Conf.Case == "load")
                {
                    Conf.Line("subscribe late");
                    m_load.completed += o => Conf.Line("completed late " + State(o));
                    Conf.Line("subscribed late");
                }
                else if (Conf.Case == "unload")
                {
                    Conf.Line("unload");
                    m_unloading = true;
                    Watch(SceneManager.UnloadSceneAsync(SceneManager.GetSceneByName("AsyncOp")), "unload");
                }
            }
            if (m_tag != "" && m_ref >= 0 && Frame == m_ref + 3 && (Conf.Case != "unload" || m_tag == "U")) Finish();
        }

        IEnumerator Ticker()
        {
            for (;;)
            {
                yield return null;
                Mark("coroutine");
            }
        }

        void LateUpdate()
        {
            Mark("late");
        }
    }
}

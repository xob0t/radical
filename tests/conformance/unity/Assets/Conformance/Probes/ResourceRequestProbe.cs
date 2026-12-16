using System.Collections;
using UnityEngine;
using UnityEngine.SceneManagement;

namespace RadicalConformance
{
    [ConformanceProbe("resource-request")]
    public class ResourceRequestProbe : Probe
    {
        public override int Frames { get { return 3000; } }

        ResourceRequest m_cached, m_update;
        AsyncOperation m_scene;
        int m_boot, m_held = -1, m_completed;

        void Awake()
        {
            if (Conf.Case == "hold") return;
            m_boot = Time.frameCount;
            SceneManager.sceneLoaded += Loaded;
            Request("cold", "Cold");
            Resources.Load<TextAsset>("Warm");
            m_cached = Request("cached", "Warm");
            Request("missing", "Missing");
            Conf.Line("awake end");
        }

        void Loaded(Scene scene, LoadSceneMode mode)
        {
            Conf.Line("scene loaded");
            SceneManager.sceneLoaded -= Loaded;
        }

        ResourceRequest Request(string label, string path)
        {
            ResourceRequest r = Resources.LoadAsync<TextAsset>(path);
            Conf.Line("request " + label + " done=" + Conf.B(r.isDone));
            r.completed += o =>
            {
                Conf.Line("complete " + label + " done=" + Conf.B(o.isDone) + " progress=" + Conf.F(o.progress)
                          + " asset=" + Conf.B(r.asset != null) + " boot=" + Conf.B(Time.frameCount == m_boot));
                m_completed++;
            };
            StartCoroutine(Wait(r, label));
            return r;
        }

        IEnumerator Wait(ResourceRequest r, string label)
        {
            yield return r;
            Conf.Line("resume " + label + " done=" + Conf.B(r.isDone));
        }

        void Start()
        {
            if (Conf.Case == "hold")
            {
                m_scene = SceneManager.LoadSceneAsync("AsyncOp", LoadSceneMode.Additive);
                m_scene.allowSceneActivation = false;
                m_scene.completed += o => Conf.Line("scene complete");
                m_update = Request("queued", "Cold");
                return;
            }
            Conf.Line("start");
        }

        protected override void Step()
        {
            if (m_scene != null)
            {
                if (m_held < 0 && m_scene.progress >= 0.9f) m_held = Frame;
                if (m_held >= 0 && Frame == m_held + 2)
                {
                    Conf.Line("release requestDone=" + Conf.B(m_update.isDone));
                    m_scene.allowSceneActivation = true;
                }
                if (m_scene.isDone && m_completed == 1) Finish();
                return;
            }
            if (Frame == 0) m_update = Request("update", "Warm");
            if (m_completed != 4) return;
            Conf.Line("subscribe late");
            m_cached.completed += o => Conf.Line("complete late done=" + Conf.B(o.isDone));
            Conf.Line("subscribed late");
            Finish();
        }

        void LateUpdate()
        {
            if (m_scene == null && Frame == 0) Conf.Line("late update done=" + Conf.B(m_update.isDone));
        }
    }
}

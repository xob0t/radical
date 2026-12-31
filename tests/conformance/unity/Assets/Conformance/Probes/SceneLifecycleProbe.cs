using System.Collections;
using System.Collections.Generic;
using UnityEngine;
using UnityEngine.SceneManagement;

namespace RadicalConformance
{
    [ConformanceProbe("integration-scene-lifecycle")]
    public class SceneLifecycleProbe : Probe
    {
        GameObject m_carrier;
        SceneLifecycleActor m_carrierActor;

        public override int Frames { get { return 300; } }

        void OnDisable()
        {
            SceneManager.sceneLoaded -= OnSceneLoaded;
            SceneManager.sceneUnloaded -= OnSceneUnloaded;
            SceneLifecycleActor.Logging = false;
        }

        void OnSceneLoaded(Scene s, LoadSceneMode mode)
        {
            Conf.Line("sceneLoaded " + s.name + " " + mode);
        }

        void OnSceneUnloaded(Scene s)
        {
            Conf.Line("sceneUnloaded " + s.name);
        }

        protected override void Step()
        {
            if (Frame == 0) StartCoroutine(RunFlow());
        }

        IEnumerator RunFlow()
        {
            // Subscribe after the initial scene load, matching AsyncOpProbe (Unity reports the first scene with an
            // undocumented internal mode).
            SceneManager.sceneLoaded += OnSceneLoaded;
            SceneManager.sceneUnloaded += OnSceneUnloaded;
            SceneLifecycleActor.Logging = true;
            m_carrier = new GameObject("Carrier");
            m_carrierActor = m_carrier.AddComponent<SceneLifecycleActor>();
            DontDestroyOnLoad(m_carrier);
            Conf.Line("carrier scene=" + m_carrier.scene.name + " scenes=" + SceneManager.sceneCount);

            AsyncOperation loadOp = SceneManager.LoadSceneAsync("LifecycleStage", LoadSceneMode.Additive);
            loadOp.completed += op => Conf.Line("loadCompleted done=" + Conf.B(op.isDone));
            yield return loadOp;

            Scene stage = SceneManager.GetSceneByName("LifecycleStage");
            var roots = new List<GameObject>();
            stage.GetRootGameObjects(roots);
            Conf.Begin("loaded");
            Conf.Add("valid", Conf.B(stage.IsValid()));
            Conf.Add("loaded", Conf.B(stage.isLoaded));
            Conf.Add("scenes", SceneManager.sceneCount);
            Conf.Add("roots", roots.Count);
            for (int i = 0; i < roots.Count; i++) Conf.Add("r" + i, roots[i].name);
            Conf.End();

            GameObject stageRoot = roots[0];
            SceneLifecycleActor stageActor = stageRoot.GetComponent<SceneLifecycleActor>();
            GameObject stageInactive = roots[1];
            stageInactive.SetActive(true);

            var guest = new GameObject("Guest");
            var guestActor = guest.AddComponent<SceneLifecycleActor>();
            SceneManager.MoveGameObjectToScene(guest, stage);
            stage.GetRootGameObjects(roots);
            Conf.Line("moved roots=" + roots.Count + " guestScene=" + guest.scene.name);

            AsyncOperation unloadOp = SceneManager.UnloadSceneAsync(stage);
            unloadOp.completed += op => Conf.Line("unloadCompleted done=" + Conf.B(op.isDone));
            yield return unloadOp;

            Conf.Begin("afterUnload");
            Conf.Add("scenes", SceneManager.sceneCount);
            Conf.Add("stageLoaded", Conf.B(stage.isLoaded));
            Conf.Add("rootNull", Conf.B(stageRoot == null));
            Conf.Add("rootRefNull", Conf.B(ReferenceEquals(stageRoot, null)));
            Conf.Add("actorNull", Conf.B(stageActor == null));
            Conf.Add("guestNull", Conf.B(guest == null));
            Conf.Add("guestActorNull", Conf.B(guestActor == null));
            Conf.Add("carrierAlive", Conf.B(m_carrier != null && m_carrierActor != null));
            Conf.Add("carrierScene", m_carrier.scene.name);
            Conf.End();

            AsyncOperation cleanOp = Resources.UnloadUnusedAssets();
            yield return cleanOp;
            Conf.Line("cleanup done=" + Conf.B(cleanOp.isDone) + " carrierAlive=" + Conf.B(m_carrier != null));

            DestroyImmediate(m_carrier);
            Conf.Line("carrierDestroyed null=" + Conf.B(m_carrier == null) +
                      " refNull=" + Conf.B(ReferenceEquals(m_carrier, null)));
            SceneLifecycleActor.Logging = false;
            Finish();
        }
    }
}

// SceneManager.MergeScenes: the probe loads the scene ConformanceExtra additively (its root ExtraRoot runs a
// coroutine that counts WaitForSeconds(0.1) steps), checks that merging a scene into itself throws, then merges the
// active scene (the probe's own) into ConformanceExtra, as a game merges its loading scene into the level it loaded.
// Logged: the scene count, the active scene, each scene's roots, sceneUnloaded, and that the probe and the ticker
// keep running in the merged scene.
using System;
using UnityEngine;
using UnityEngine.SceneManagement;

namespace RadicalConformance
{
    [ConformanceProbe("merge")]
    public class MergeProbe : Probe
    {
        AsyncOperation load;
        string unloaded = "";

        public override int Frames { get { return 60; } }

        void OnEnable() { SceneManager.sceneUnloaded += OnUnloaded; }
        void OnDisable() { SceneManager.sceneUnloaded -= OnUnloaded; }
        void OnUnloaded(Scene s) { unloaded += s.name + ";"; }

        static string Roots(Scene s)
        {
            if (!s.IsValid() || !s.isLoaded) return "-";
            var names = new System.Collections.Generic.List<string>();
            foreach (var go in s.GetRootGameObjects()) names.Add(go.name);
            names.Sort(StringComparer.Ordinal);
            return string.Join(",", names.ToArray());
        }

        void State(string tag)
        {
            Scene extra = SceneManager.GetSceneByName("ConformanceExtra");
            Conf.Begin(tag);
            Conf.Add("frame", Frame);
            Conf.Add("scenes", SceneManager.sceneCount);
            Conf.Add("active", SceneManager.GetActiveScene().name);
            Conf.Add("extra_loaded", Conf.B(extra.isLoaded));
            Conf.Add("extra_roots", Roots(extra));
            Conf.Add("probe_scene", gameObject.scene.name);
            Conf.Add("unloaded", unloaded == "" ? "-" : unloaded);
            Conf.Add("ticks", MergeTicker.Ticks);
            Conf.End();
        }

        protected override void Step()
        {
            if (Frame == 0) load = SceneManager.LoadSceneAsync("ConformanceExtra", LoadSceneMode.Additive);
            if (load == null || !load.isDone || Frame < 5) return;
            if (Frame == 5)
            {
                State("loaded");
                Scene extra = SceneManager.GetSceneByName("ConformanceExtra");
                try
                {
                    SceneManager.MergeScenes(extra, extra);
                    Conf.Line("self-merge no-exception");
                }
                catch (ArgumentException) { Conf.Line("self-merge ArgumentException"); }
                SceneManager.MergeScenes(SceneManager.GetActiveScene(), extra);
                State("merged");
            }
            if (Frame == 6 || Frame == 30) State("after");
            if (Frame == 30) Finish();
        }
    }
}

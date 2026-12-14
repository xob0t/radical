using System;
using System.Collections.Generic;
using System.Reflection;
using UnityEngine;
using UnityEngine.SceneManagement;

namespace RadicalConformance
{
    [ConformanceProbe("scene-roots")]
    public class SceneRootsProbe : Probe
    {
        AsyncOperation load;
        public override int Frames { get { return 60; } }

        static void Read(string tag, Scene scene, List<GameObject> roots)
        {
            const BindingFlags flags = BindingFlags.NonPublic | BindingFlags.Instance;
            var items = typeof(List<GameObject>).GetField("_items", flags);
            var version = typeof(List<GameObject>).GetField("_version", flags);
            var before = items.GetValue(roots);
            int v = (int)version.GetValue(roots);
            var it = roots.GetEnumerator();
            scene.GetRootGameObjects(roots);
            bool invalidated = false;
            try { it.MoveNext(); }
            catch (InvalidOperationException) { invalidated = true; }

            var slots = (GameObject[])items.GetValue(roots);
            int stale = 0;
            for (int i = roots.Count; i < slots.Length; i++)
                if (!ReferenceEquals(slots[i], null)) stale++;
            Conf.Begin(tag);
            Conf.Add("count", roots.Count);
            Conf.Add("capacity", roots.Capacity);
            Conf.Add("same", Conf.B(ReferenceEquals(before, slots)));
            Conf.Add("version", (int)version.GetValue(roots) - v);
            Conf.Add("invalidated", Conf.B(invalidated));
            Conf.Add("stale", stale);
            for (int i = 0; i < roots.Count; i++) Conf.Add("root", roots[i].name);
            Conf.End();
        }

        protected override void Step()
        {
            if (Frame == 0) load = SceneManager.LoadSceneAsync("ConformanceExtra", LoadSceneMode.Additive);
            if (load == null || !load.isDone) return;
            var scene = SceneManager.GetSceneByName("ConformanceExtra");
            var roots = new List<GameObject>();
            Read("grow", scene, roots);
            var extra = roots[0];
            var other = new GameObject("Other");
            SceneManager.MoveGameObjectToScene(other, scene);
            roots.Capacity = 8;
            roots.Add(gameObject);
            roots.Add(gameObject);
            Read("reserved", scene, roots);
            Read("repeat", scene, roots);
            SceneManager.MoveGameObjectToScene(extra, gameObject.scene);
            Read("shrink", scene, roots);
            SceneManager.MoveGameObjectToScene(other, gameObject.scene);
            Read("empty", scene, roots);
            Read("still-empty", scene, roots);
            Finish();
        }
    }
}

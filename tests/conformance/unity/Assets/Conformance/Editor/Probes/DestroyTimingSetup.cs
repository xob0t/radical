// The destroy-timing probe (DestroyTimingProbe.cs): its Target child (with a Child of its own), and the scene DestroyTiming whose root destroys
// that target from its Awake.
using UnityEditor.SceneManagement;
using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class DestroyTimingSetup
    {
        [ProbeSetup]
        static void Setup(DestroyTimingProbe probe)
        {
            GameObject target = Child(probe.transform, "Target");
            target.AddComponent<DestroyTimingLog>();
            Child(target.transform, "Child").AddComponent<DestroyTimingLog>();
            target.SetActive(false);
            probe.target = target;
        }

        [ConformanceScene]
        static string MakeDestroyTimingScene()
        {
            var scene = EditorSceneManager.NewScene(NewSceneSetup.EmptyScene, NewSceneMode.Single);
            new GameObject("DestroyRoot").AddComponent<DestroyOnAwake>();
            string path = Gen + "/DestroyTiming.unity";
            EditorSceneManager.SaveScene(scene, path);
            return path;
        }
    }
}

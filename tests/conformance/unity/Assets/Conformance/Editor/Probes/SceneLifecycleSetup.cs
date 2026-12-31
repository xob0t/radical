using UnityEditor.SceneManagement;
using UnityEngine;

namespace RadicalConformance
{
    static class SceneLifecycleSetup
    {
        [ConformanceScene]
        static string MakeLifecycleStage()
        {
            var scene = EditorSceneManager.NewScene(NewSceneSetup.EmptyScene, NewSceneMode.Single);
            var root = new GameObject("StageRoot");
            root.AddComponent<SceneLifecycleActor>();
            var child = new GameObject("StageChild");
            child.transform.SetParent(root.transform, false);
            child.AddComponent<SceneLifecycleActor>();
            var inactive = new GameObject("StageInactive");
            inactive.SetActive(false);
            inactive.AddComponent<SceneLifecycleActor>();
            string path = ConformanceBuild.Gen + "/LifecycleStage.unity";
            EditorSceneManager.SaveScene(scene, path);
            return path;
        }
    }
}

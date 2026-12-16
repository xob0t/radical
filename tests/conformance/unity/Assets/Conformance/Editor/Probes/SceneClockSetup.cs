using UnityEditor.SceneManagement;
using UnityEngine;

namespace RadicalConformance
{
    static class SceneClockSetup
    {
        [ConformanceScene]
        static string Make()
        {
            var scene = EditorSceneManager.NewScene(NewSceneSetup.EmptyScene, NewSceneMode.Single);
            new GameObject("Clock").AddComponent<SceneClockLog>();
            string path = ConformanceBuild.Gen + "/SceneClock.unity";
            EditorSceneManager.SaveScene(scene, path);
            return path;
        }
    }
}

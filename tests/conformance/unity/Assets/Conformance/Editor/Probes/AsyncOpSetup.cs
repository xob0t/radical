// The async-op probe's scene (AsyncOpProbe.cs): one root, AsyncRoot, with the logger.
using UnityEditor.SceneManagement;
using UnityEngine;

namespace RadicalConformance
{
    static class AsyncOpSetup
    {
        [ConformanceScene]
        static string MakeAsyncOpScene()
        {
            var scene = EditorSceneManager.NewScene(NewSceneSetup.EmptyScene, NewSceneMode.Single);
            new GameObject("AsyncRoot").AddComponent<AsyncOpLog>();
            string path = ConformanceBuild.Gen + "/AsyncOp.unity";
            EditorSceneManager.SaveScene(scene, path);
            return path;
        }
    }
}

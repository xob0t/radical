// The merge probe's second scene (MergeProbe.cs): one root, ExtraRoot, with the ticker.
using UnityEditor.SceneManagement;
using UnityEngine;

namespace RadicalConformance
{
    static class MergeSetup
    {
        [ConformanceScene]
        static string MakeExtraScene()
        {
            var scene = EditorSceneManager.NewScene(NewSceneSetup.EmptyScene, NewSceneMode.Single);
            new GameObject("ExtraRoot").AddComponent<MergeTicker>();
            string path = ConformanceBuild.Gen + "/ConformanceExtra.unity";
            EditorSceneManager.SaveScene(scene, path);
            return path;
        }
    }
}

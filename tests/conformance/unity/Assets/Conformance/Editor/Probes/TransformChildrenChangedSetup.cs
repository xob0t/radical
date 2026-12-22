// Scene for TransformChildrenChangedProbe's scene-unload check: SceneParent -> SceneChild, both watched.
using UnityEditor.SceneManagement;
using UnityEngine;

namespace RadicalConformance
{
    static class TransformChildrenChangedSetup
    {
        [ConformanceScene]
        static string MakeTransformChildrenScene()
        {
            var scene = EditorSceneManager.NewScene(NewSceneSetup.EmptyScene, NewSceneMode.Single);
            var parent = new GameObject("SceneParent");
            var pw = parent.AddComponent<TransformChildrenWatcher>();
            pw.label = "SceneParent";
            pw.logLifecycle = true;
            var child = new GameObject("SceneChild");
            child.transform.SetParent(parent.transform, false);
            var cw = child.AddComponent<TransformChildrenWatcher>();
            cw.label = "SceneChild";
            cw.logLifecycle = false;
            string path = ConformanceBuild.Gen + "/TransformChildrenScene.unity";
            EditorSceneManager.SaveScene(scene, path);
            return path;
        }
    }
}

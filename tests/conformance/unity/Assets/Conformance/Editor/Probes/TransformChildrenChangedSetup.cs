// Scene and prefab setup for TransformChildrenChangedProbe:
// - TransformChildrenScene.unity: SceneParent -> SceneChild, both watched (scene-unload check).
// - TransformChildrenPrefab.prefab: persistent prefab asset PrefabParent -> PrefabChild, both watched (edge case).
using UnityEditor;
using UnityEditor.SceneManagement;
using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class TransformChildrenChangedSetup
    {
        [ProbeSetup]
        static void Setup(TransformChildrenChangedProbe probe)
        {
            var root = new GameObject("PrefabParent");
            var pw = root.AddComponent<TransformChildrenWatcher>();
            pw.label = "PrefabParent";
            pw.logLifecycle = false;
            var child = new GameObject("PrefabChild");
            child.transform.SetParent(root.transform, false);
            var cw = child.AddComponent<TransformChildrenWatcher>();
            cw.label = "PrefabChild";
            cw.logLifecycle = false;
            string path = Gen + "/TransformChildrenPrefab.prefab";
            AssetDatabase.DeleteAsset(path);
            probe.prefabAsset = PrefabUtility.SaveAsPrefabAsset(root, path);
            Object.DestroyImmediate(root);
        }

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
            string path = Gen + "/TransformChildrenScene.unity";
            EditorSceneManager.SaveScene(scene, path);
            return path;
        }
    }
}

// The asset-object probe (AssetObjectProbe.cs): a prefab asset AssetObject (root and child, AssetObjectLog on each),
// referenced by the probe and never instantiated.
using UnityEditor;
using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class AssetObjectSetup
    {
        [ProbeSetup]
        static void Setup(AssetObjectProbe probe)
        {
            var root = new GameObject("AssetObject");
            root.AddComponent<AssetObjectLog>();
            var child = new GameObject("AssetChild");
            child.transform.SetParent(root.transform, false);
            child.AddComponent<AssetObjectLog>();
            string path = Gen + "/AssetObject.prefab";
            AssetDatabase.DeleteAsset(path);
            probe.asset = PrefabUtility.SaveAsPrefabAsset(root, path);
            Object.DestroyImmediate(root);
        }
    }
}

using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class StaticBatchSetup
    {
        [ProbeSetup]
        static void Setup(StaticBatchProbe probe)
        {
            var mesh = new Mesh { name = "BatchTriangle" };
            mesh.vertices = new[] { new Vector3(-1, -1, 0), new Vector3(0, 1, 0), new Vector3(1, -1, 0) };
            mesh.triangles = new[] { 0, 1, 2 };
            Save(mesh, "BatchTriangle.asset");
            var material = new Material(Shader.Find("Unlit/Color"));
            Save(material, "BatchTriangle.mat");
            Combine(probe, mesh, material, null);
            var root = new GameObject("BatchRoot");
            root.transform.position = new Vector3(16, 0, 0);
            root.transform.localScale = new Vector3(2, 1, 1);
            Combine(probe, mesh, material, root);
            root.transform.SetParent(probe.transform, false);
        }

        static void Combine(StaticBatchProbe probe, Mesh mesh, Material material, GameObject root)
        {
            var members = new GameObject[2];
            for (int i = 0; i < members.Length; ++i)
            {
                int x = i == 0 ? -4 : 8;
                GameObject go = members[i] = new GameObject((root ? "Rooted" : "World") + x);
                if (root) go.transform.SetParent(root.transform, false);
                go.transform.localPosition = new Vector3(x, 0, 0);
                go.AddComponent<MeshFilter>().sharedMesh = mesh;
                go.AddComponent<MeshRenderer>().sharedMaterial = material;
            }
            // Combine while active, before parenting under the runner's inactive probe.
            StaticBatchingUtility.Combine(members, root);
            if (!root)
                foreach (GameObject go in members) go.transform.SetParent(probe.transform, false);
        }
    }
}

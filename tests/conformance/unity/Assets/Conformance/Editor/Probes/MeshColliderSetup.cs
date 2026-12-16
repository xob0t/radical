using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class MeshColliderSetup
    {
        [ProbeSetup]
        static void Setup(MeshColliderProbe probe)
        {
            var mesh = new Mesh { name = "Half floor" };
            mesh.vertices = new[] { Vector3.zero, Vector3.forward * 4, Vector3.right * 4 };
            mesh.triangles = new[] { 0, 1, 2 };
            Save(mesh, "HalfFloor.asset");
            var floor = Child(probe.transform, "Floor");
            floor.layer = 8;
            floor.AddComponent<MeshCollider>().sharedMesh = mesh;
        }
    }
}

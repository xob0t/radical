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
            var floorCollider = floor.AddComponent<MeshCollider>();
            floorCollider.cookingOptions |= MeshColliderCookingOptions.UseFastMidphase;
            floorCollider.sharedMesh = mesh;

            // Two disconnected end caps. Only the convex hull has a surface between them.
            var caps = new Mesh { name = "Ramp caps" };
            caps.vertices = new[] { Vector3.zero, Vector3.up, Vector3.forward * 2,
                new Vector3(2, 0, 0), new Vector3(2, 1, 0), new Vector3(2, 0, 2) };
            caps.triangles = new[] { 0, 1, 2, 3, 5, 4 };
            Save(caps, "RampCaps.asset");
            var body = Child(probe.transform, "Body");
            body.transform.localPosition = Vector3.right * 10;
            body.AddComponent<Rigidbody>().isKinematic = true;
            var ramp = Child(body.transform, "Ramp");
            ramp.layer = 8;
            ramp.transform.localPosition = Vector3.right;
            var collider = ramp.AddComponent<MeshCollider>();
            collider.convex = true;
            collider.sharedMesh = caps;
        }
    }
}

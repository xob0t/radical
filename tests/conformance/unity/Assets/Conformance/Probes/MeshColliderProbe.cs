using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("physics3d-mesh")]
    public class MeshColliderProbe : Probe
    {
        static void Cast(string label, MeshCollider floor, float x, float z, int mask = 1 << 8)
        {
            Physics.SyncTransforms();
            RaycastHit hit;
            bool found = Physics.Raycast(new Vector3(x, 3, z), Vector3.down, out hit, 8, mask);
            Conf.Line(label + " " + (found ? Conf.B(hit.collider == floor) + " " + Conf.P(hit.distance)
                                      + " " + Conf.P(hit.normal.y) : "miss"));
        }

        protected override void Step()
        {
            if (Frame != 0) return;
            var floor = GetComponentInChildren<MeshCollider>();
            var mesh = floor.sharedMesh;
            Conf.Line("asset " + mesh.vertexCount + " convex " + Conf.B(floor.convex));
            Cast("floor", floor, 1, 1);
            Cast("gap", floor, 3, 3);
            Cast("excluded", floor, 1, 1, 1 << 9);
            var clone = Object.Instantiate(floor);
            clone.transform.localScale = new Vector3(-2, 1, 1);
            clone.transform.position = Vector3.down;
            Conf.Line("shared " + Conf.B(clone.sharedMesh == mesh));
            Cast("mirrored", clone, -5, 1);
            floor.enabled = false;
            Cast("disabled", floor, 1, 1);
            clone.sharedMesh = null;
            Cast("removed", clone, -5, 1);
            clone.sharedMesh = mesh;
            Cast("restored", clone, -5, 1);
            Object.DestroyImmediate(clone.gameObject);
            Cast("destroyed", floor, -5, 1);

            var body = GetComponentInChildren<Rigidbody>();
            var ramp = body.GetComponentInChildren<MeshCollider>();
            Conf.Line("convex " + Conf.B(ramp.convex));
            Cast("attached", ramp, 12, 1);
            body.transform.position = Vector3.right * 15;
            Cast("vacated", ramp, 12, 1);
            Cast("moved", ramp, 17, 1);
            floor.sharedMesh = ramp.sharedMesh;
            floor.transform.localScale = new Vector3(-2, 2, 1);
            floor.enabled = true;
            Cast("open", floor, -3, 1);
            floor.convex = true;
            Cast("hull", floor, -3, 1);
            Cast("outside", floor, 1, 1);
            floor.convex = false;
            Cast("reopened", floor, -3, 1);
            Finish();
        }
    }
}

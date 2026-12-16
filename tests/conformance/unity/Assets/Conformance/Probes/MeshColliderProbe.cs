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
            Finish();
        }
    }
}

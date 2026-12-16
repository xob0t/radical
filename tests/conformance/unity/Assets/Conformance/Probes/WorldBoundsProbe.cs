using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("world-bounds")]
    public class WorldBoundsProbe : Probe
    {
        protected override void Step()
        {
            var subject = new GameObject("Bounds");
            var mesh = new Mesh();
            mesh.vertices = new[] { Vector3.one * -0.5f, Vector3.one * 0.5f, Vector3.up * 0.5f };
            mesh.triangles = new[] { 0, 1, 2 };
            mesh.RecalculateBounds();
            subject.AddComponent<MeshFilter>().sharedMesh = mesh;
            subject.AddComponent<MeshRenderer>();
            subject.transform.position = new Vector3(-3, 4, 2);
            subject.transform.localScale = new Vector3(2, 4, 6);
            var bounds = subject.GetComponent<Renderer>().bounds;
            Conf.Begin("world");
            Conf.Add("center", Conf.V(bounds.center));
            Conf.Add("size", Conf.V(bounds.size));
            Conf.Add("min", Conf.B(bounds.Contains(bounds.min)));
            Conf.Add("max", Conf.B(bounds.Contains(bounds.max)));
            Conf.Add("outside", Conf.B(bounds.Contains(bounds.max + Vector3.up)));
            bounds.extents = Vector3.zero;
            Conf.Add("point", Conf.B(bounds.Contains(bounds.center)));
            bounds.extents = new Vector3(1, -1, 2);
            Conf.Add("negative", Conf.B(bounds.Contains(bounds.center)));
            Conf.End();
            Finish();
        }
    }
}

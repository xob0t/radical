using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class CameraDepthStackSetup
    {
        [ProbeSetup]
        static void Setup(CameraDepthStackProbe probe)
        {
            var mesh = new Mesh();
            mesh.vertices = new[] { new Vector3(-1,-1), new Vector3(-1,1), new Vector3(1,1), new Vector3(1,-1) };
            mesh.triangles = new[] { 0, 1, 2, 0, 2, 3 };
            Save(mesh, "DepthStack.asset");
            probe.first = Make(Child(probe.transform, "First"), 25, mesh, Color.red, 1);
            Make(probe.gameObject, 26, mesh, Color.green, 3);
            probe.last = Make(Child(probe.transform, "Last"), 27, mesh, Color.blue, 5);
        }

        static Camera Make(GameObject go, int layer, Mesh mesh, Color color, float distance)
        {
            var cam = go.AddComponent<Camera>();
            cam.depth = layer;
            cam.orthographic = true;
            cam.orthographicSize = 1;
            cam.nearClipPlane = 0.1f;
            cam.farClipPlane = 10;
            cam.allowHDR = cam.allowMSAA = false;
            cam.cullingMask = 1 << layer;
            bool first = layer == 25;
            cam.clearFlags = first ? CameraClearFlags.SolidColor : CameraClearFlags.Nothing;
            cam.backgroundColor = Color.blue;
            var quad = Child(go.transform, "Quad");
            quad.layer = layer;
            quad.transform.localPosition = new Vector3(first ? -.5f : 0, 0, distance);
            quad.transform.localScale = new Vector3(first ? .5f : 1, 1, 1);
            var mat = new Material(Shader.Find("Unlit/Color"));
            mat.color = color;
            Save(mat, "DepthStack" + layer + ".mat");
            quad.AddComponent<MeshFilter>().sharedMesh = mesh;
            quad.AddComponent<MeshRenderer>().sharedMaterial = mat;
            return cam;
        }
    }
}

using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class PrepassSetup
    {
        [ProbeSetup]
        static void Setup(PrepassProbe probe)
        {
            var camera = probe.gameObject.AddComponent<Camera>();
            camera.renderingPath = RenderingPath.DeferredLighting;
            camera.allowHDR = false;
            camera.allowMSAA = false;
            camera.clearFlags = CameraClearFlags.SolidColor;
            camera.backgroundColor = Color.red;

            var sun = Child(probe.transform, "Sun").AddComponent<Light>();
            sun.type = LightType.Directional;
            sun.transform.localRotation = Quaternion.Euler(0, -60, 0);
            var mat = new Material(Shader.Find("Hidden/Conformance/Prepass"));
            Save(mat, "Prepass.mat");
            var quad = Child(probe.transform, "Quad");
            quad.transform.localPosition = new Vector3(0, 0, 2);
            var mesh = new Mesh();
            mesh.vertices = new[] { new Vector3(-1,-1), new Vector3(-1,1), new Vector3(1,1), new Vector3(1,-1) };
            mesh.triangles = new[] { 0, 1, 2, 0, 2, 3 };
            Save(mesh, "Prepass.asset");
            quad.AddComponent<MeshFilter>().sharedMesh = mesh;
            quad.AddComponent<MeshRenderer>().sharedMaterial = mat;
        }
    }
}

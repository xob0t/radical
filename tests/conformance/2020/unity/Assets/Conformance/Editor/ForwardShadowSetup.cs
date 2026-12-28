using UnityEngine;
using UnityEngine.Rendering;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class ForwardShadowSetup
    {
        [ProbeSetup]
        static void Setup(ForwardShadowProbe probe)
        {
            var camera = probe.gameObject.AddComponent<Camera>();
            camera.renderingPath = RenderingPath.Forward;
            camera.orthographic = true;
            camera.orthographicSize = 1f;
            camera.allowHDR = false;
            camera.allowMSAA = false;
            camera.clearFlags = CameraClearFlags.SolidColor;
            camera.backgroundColor = Color.black;
            var lamp = Child(probe.transform, "Lamp").AddComponent<Light>();
            lamp.type = LightType.Spot;
            lamp.renderMode = LightRenderMode.ForcePixel;
            lamp.spotAngle = 90f;
            lamp.range = 10f;
            lamp.shadows = LightShadows.Hard;
            var material = new Material(Shader.Find("Standard"));
            material.SetFloat("_Glossiness", 0);
            Save(material, "ForwardShadow.mat");
            var quad = new Mesh();
            quad.vertices = new[] { new Vector3(-1,-1), new Vector3(-1,1), new Vector3(1,1), new Vector3(1,-1) };
            quad.triangles = new[] { 0, 1, 2, 0, 2, 3 };
            quad.RecalculateNormals();
            Save(quad, "ForwardShadow.asset");
            for (int i = 0; i < 2; ++i)
            {
                var go = Child(probe.transform, i == 0 ? "Receiver" : "Caster");
                go.transform.localPosition = new Vector3(0, 0, i == 0 ? 2 : 1);
                if (i == 1) go.transform.localScale = Vector3.one * 0.2f;
                go.AddComponent<MeshFilter>().sharedMesh = quad;
                var renderer = go.AddComponent<MeshRenderer>();
                renderer.sharedMaterial = material;
                renderer.shadowCastingMode = i == 0 ? ShadowCastingMode.Off : ShadowCastingMode.ShadowsOnly;
            }
        }
    }
}

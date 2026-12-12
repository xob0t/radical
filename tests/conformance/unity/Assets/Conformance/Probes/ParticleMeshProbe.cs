// ParticleSystemRenderer's Mesh render mode against its billboards: what BakeMesh gives for two particles drawn as a
// mesh made in code (a quad cropped to the top middle of the billboard, as games crop flame quads) and as billboards.
// Cases (Conf.Case): mesh, billboard.
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("particle-mesh")]
    public class ParticleMeshProbe : Probe
    {
        protected override void Step()
        {
            if (Frame != 0) return;
            var camGo = new GameObject("ParticleMeshCamera");
            camGo.transform.position = new Vector3(0f, 0f, -10f);
            var cam = camGo.AddComponent<Camera>();
            cam.orthographic = true;
            cam.orthographicSize = 5f;
            cam.enabled = false;

            var go = new GameObject("ParticleMeshSystem");
            go.SetActive(false);
            go.transform.position = new Vector3(10f, 0f, 0f);
            var ps = go.AddComponent<ParticleSystem>();
            var main = ps.main;
            main.playOnAwake = false;
            main.startSpeed = 0f;
            main.startLifetime = 10f;
            main.startSize = 2f;
            main.simulationSpace = ParticleSystemSimulationSpace.Local;
            var emission = ps.emission;
            emission.rateOverTime = 0f;
            var shape = ps.shape;
            shape.enabled = false;

            var quad = new Mesh();
            quad.vertices = new[]
            {
                new Vector3(-0.1f, 0f, 0f), new Vector3(0.1f, 0f, 0f), new Vector3(-0.1f, 0.5f, 0f), new Vector3(0.1f, 0.5f, 0f)
            };
            quad.uv = new[] { new Vector2(0.4f, 0.5f), new Vector2(0.6f, 0.5f), new Vector2(0.4f, 1f), new Vector2(0.6f, 1f) };
            quad.triangles = new[] { 0, 2, 1, 2, 3, 1 };

            var r = go.GetComponent<ParticleSystemRenderer>();
            r.alignment = ParticleSystemRenderSpace.View;
            r.maxParticleSize = 10f;
            if (Conf.Case == "mesh")
            {
                r.mesh = quad;
                r.renderMode = ParticleSystemRenderMode.Mesh;
            }
            else
            {
                r.renderMode = ParticleSystemRenderMode.Billboard;
            }
            go.SetActive(true);

            var a = new ParticleSystem.EmitParams();
            a.position = Vector3.zero;
            a.applyShapeToPosition = false;
            ps.Emit(a, 1);
            var b = new ParticleSystem.EmitParams();
            b.position = new Vector3(1f, 0f, 0f);
            b.startSize = 1f;
            b.applyShapeToPosition = false;
            ps.Emit(b, 1);

            Conf.Begin("renderer");
            Conf.Add("mode", ((int)r.renderMode).ToString());
            Conf.Add("mesh", r.mesh == quad ? "quad" : (r.mesh == null ? "null" : "other"));
            Conf.Add("count", ps.particleCount);
            Conf.End();

            var baked = new Mesh();
            r.BakeMesh(baked, cam, ParticleSystemBakeMeshOptions.BakePosition | ParticleSystemBakeMeshOptions.BakeRotationAndScale);
            Vector3[] v = baked.vertices;
            Vector2[] uv = baked.uv;
            int[] tri = baked.triangles;
            Conf.Begin("baked");
            Conf.Add("vertices", v.Length);
            Conf.Add("indices", tri.Length);
            Conf.End();
            // Particles may come out in either order: each vertex as a line, sorted by position, then UV.
            var lines = new System.Collections.Generic.List<string>();
            for (int i = 0; i < v.Length; i++)
                lines.Add("v " + Conf.V(v[i]) + " uv " + (i < uv.Length ? Conf.V(uv[i]) : "-"));
            lines.Sort(System.StringComparer.Ordinal);
            for (int i = 0; i < lines.Count; i++) Conf.Line(lines[i]);
            // The triangles by the positions of their corners, so the order of particles and vertices doesn't matter.
            var tris = new System.Collections.Generic.List<string>();
            for (int i = 0; i + 2 < tri.Length; i += 3)
            {
                string[] c = { Conf.V(v[tri[i]]), Conf.V(v[tri[i + 1]]), Conf.V(v[tri[i + 2]]) };
                // Rotate to start at the smallest corner (winding kept).
                int m = 0;
                for (int k = 1; k < 3; k++)
                    if (string.CompareOrdinal(c[k], c[m]) < 0) m = k;
                tris.Add("tri " + c[m] + " " + c[(m + 1) % 3] + " " + c[(m + 2) % 3]);
            }
            tris.Sort(System.StringComparer.Ordinal);
            for (int i = 0; i < tris.Count; i++) Conf.Line(tris[i]);
            Finish();
        }
    }
}

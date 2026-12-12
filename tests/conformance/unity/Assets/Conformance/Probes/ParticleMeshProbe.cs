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

            // Unity adds the renderer with the system ([RequireComponent]); Radical's AddComponent doesn't read that
            // attribute of an engine type yet, so the probe adds it when it's missing (not part of what is checked).
            var r = go.GetComponent<ParticleSystemRenderer>();
            if (r == null) r = go.AddComponent<ParticleSystemRenderer>();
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

            // Two particles placed with SetParticles (Emit(EmitParams) is not what this probe checks): size 2 at the
            // emitter, size 1 one unit right of it.
            ps.Emit(2);
            var parts = new ParticleSystem.Particle[2];
            int got = ps.GetParticles(parts);
            if (got == 2)
            {
                parts[0].position = Vector3.zero;
                parts[0].startSize = 2f;
                parts[0].rotation = 0f;
                parts[1].position = new Vector3(1f, 0f, 0f);
                parts[1].startSize = 1f;
                parts[1].rotation = 0f;
                ps.SetParticles(parts, 2);
            }

            Conf.Begin("renderer");
            Conf.Add("mode", ((int)r.renderMode).ToString());
            Conf.Add("mesh", r.mesh == quad ? "quad" : (r.mesh == null ? "null" : "other"));
            Conf.Add("count", ps.particleCount);
            Conf.End();

            var baked = new Mesh();
            r.BakeMesh(baked, cam, ParticleSystemBakeMeshOptions.BakePosition | ParticleSystemBakeMeshOptions.BakeRotationAndScale);
            Vector3[] v = baked.vertices;
            Vector2[] uv = baked.uv;
            Conf.Begin("baked");
            Conf.Add("vertices", v.Length);
            Conf.Add("indices", ((int)baked.GetIndexCount(0)).ToString());
            Conf.End();
            // Particles may come out in either order: each vertex as a line, sorted by position, then UV. (The
            // triangles themselves aren't logged: Radical doesn't return Mesh.triangles to scripts yet.)
            var lines = new System.Collections.Generic.List<string>();
            for (int i = 0; i < v.Length; i++)
                lines.Add("v " + Conf.V(v[i]) + " uv " + (i < uv.Length ? Conf.V(uv[i]) : "-"));
            lines.Sort(System.StringComparer.Ordinal);
            for (int i = 0; i < lines.Count; i++) Conf.Line(lines[i]);
            Finish();
        }
    }
}

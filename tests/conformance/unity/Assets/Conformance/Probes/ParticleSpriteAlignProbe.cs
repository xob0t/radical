// ParticleSystemRenderer Sprites-mode TextureSheetAnimation (including tight-cropped and multi-sprite sheets),
// Velocity render alignment, and 3D particle rotations: what BakeMesh produces under orthographic cameras.
// Cases (Conf.Case): crop, velocity, rot3d.
using System.Collections.Generic;
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("particle-sprite-align")]
    public class ParticleSpriteAlignProbe : Probe
    {
        public ParticleSystem untrimmedPs;
        public ParticleSystem untrimmedTallPs;
        public ParticleSystem croppedCenterPs;
        public ParticleSystem croppedPivotPs;
        public ParticleSystem croppedRendererPivotPs;
        public ParticleSystem multiFullCropF0Ps;
        public ParticleSystem multiFullCropF1Ps;
        public ParticleSystem multiCropFullF1Ps;
        public ParticleSystem velocityRotPs;
        public ParticleSystem velocityNoRotPs;
        public ParticleSystem velocityMeshPs;
        public ParticleSystem rot3DWorldPs;
        public ParticleSystem rot3DLocalPs;
        public ParticleSystem rot3DViewPs;
        public ParticleSystem rot3DMeshPs;
        public ParticleSystem rot3DMeshViewPs;
        public ParticleSystem rotOverLifetime3DPs;

        Camera MakeCamera(Vector3 pos, Vector3 euler)
        {
            var camGo = new GameObject("ParticleAlignCamera");
            camGo.transform.position = pos;
            camGo.transform.eulerAngles = euler;
            var cam = camGo.AddComponent<Camera>();
            cam.orthographic = true;
            cam.orthographicSize = 5f;
            cam.enabled = false;
            return cam;
        }

        void BakeAndLog(string tag, ParticleSystem ps, Camera cam, bool logUvs)
        {
            var r = ps.GetComponent<ParticleSystemRenderer>();
            var baked = new Mesh();
            r.BakeMesh(baked, cam,
                ParticleSystemBakeMeshOptions.BakePosition | ParticleSystemBakeMeshOptions.BakeRotationAndScale);
            Vector3[] v = baked.vertices;
            Vector2[] uv = baked.uv;
            Conf.Begin(tag);
            Conf.Add("v", v.Length);
            Conf.Add("i", (int)baked.GetIndexCount(0));
            Conf.End();
            var rows = new List<KeyValuePair<string, string>>(v.Length);
            for (int i = 0; i < v.Length; i++)
            {
                Vector3 p = v[i];
                if (Mathf.Abs(p.x) < 1e-6f) p.x = 0f;
                if (Mathf.Abs(p.y) < 1e-6f) p.y = 0f;
                if (Mathf.Abs(p.z) < 1e-6f) p.z = 0f;
                string uvStr = i < uv.Length ? Conf.V(uv[i]) : "-";
                string line = logUvs ? (tag + " v " + Conf.V(p) + " uv " + uvStr) : (tag + " v " + Conf.V(p));
                // Sort by UV when available so 1-ULP position rounding never flips vertex sort order.
                string key = i < uv.Length ? (uvStr + " " + line) : line;
                rows.Add(new KeyValuePair<string, string>(key, line));
            }
            rows.Sort((a, b) => string.CompareOrdinal(a.Key, b.Key));
            for (int i = 0; i < rows.Count; i++) Conf.Line(rows[i].Value);
        }

        void EmitOneAtOrigin(ParticleSystem ps)
        {
            ps.Clear(false);
            ps.Emit(1);
            var parts = new ParticleSystem.Particle[1];
            if (ps.GetParticles(parts) == 1)
            {
                parts[0].position = Vector3.zero;
                ps.SetParticles(parts, 1);
            }
        }

        void EmitOneWithVelocity(ParticleSystem ps, Vector3 vel)
        {
            ps.Clear(false);
            ps.Emit(1);
            var parts = new ParticleSystem.Particle[1];
            if (ps.GetParticles(parts) == 1)
            {
                parts[0].position = Vector3.zero;
                parts[0].velocity = vel;
                ps.SetParticles(parts, 1);
            }
        }

        protected override void Step()
        {
            if (Frame != 0) return;
            Camera cam = MakeCamera(new Vector3(0f, 0f, -10f), Vector3.zero);
            Camera camRot = MakeCamera(new Vector3(-10f, 0f, 0f), new Vector3(0f, 90f, 0f));

            if (Conf.Case == "crop")
            {
                EmitOneAtOrigin(untrimmedPs);
                BakeAndLog("untrimmed", untrimmedPs, cam, true);

                EmitOneAtOrigin(untrimmedTallPs);
                BakeAndLog("untrimmed-tall", untrimmedTallPs, cam, true);

                EmitOneAtOrigin(croppedCenterPs);
                BakeAndLog("cropped-center", croppedCenterPs, cam, true);

                EmitOneAtOrigin(croppedPivotPs);
                BakeAndLog("cropped-pivot", croppedPivotPs, cam, true);

                EmitOneAtOrigin(croppedRendererPivotPs);
                BakeAndLog("cropped-rpivot", croppedRendererPivotPs, cam, true);

                EmitOneAtOrigin(multiFullCropF0Ps);
                BakeAndLog("multi-fc-f0", multiFullCropF0Ps, cam, true);

                EmitOneAtOrigin(multiFullCropF1Ps);
                BakeAndLog("multi-fc-f1", multiFullCropF1Ps, cam, true);

                EmitOneAtOrigin(multiCropFullF1Ps);
                BakeAndLog("multi-cf-f1", multiCropFullF1Ps, cam, true);
            }
            else if (Conf.Case == "velocity")
            {
                var vels = new[]
                {
                    new KeyValuePair<string, Vector3>("vx", new Vector3(1f, 0f, 0f)),
                    new KeyValuePair<string, Vector3>("vy", new Vector3(0f, 1f, 0f)),
                    new KeyValuePair<string, Vector3>("vnx", new Vector3(-1f, 0f, 0f)),
                    new KeyValuePair<string, Vector3>("vz", new Vector3(0f, 0f, 1f)),
                    new KeyValuePair<string, Vector3>("vnz", new Vector3(0f, 0f, -1f)),
                    new KeyValuePair<string, Vector3>("vxy", new Vector3(1f, 1f, 0f)),
                    new KeyValuePair<string, Vector3>("vxyz", new Vector3(1f, 1f, 1f)),
                    new KeyValuePair<string, Vector3>("vzero", Vector3.zero),
                };
                for (int i = 0; i < vels.Length; i++)
                {
                    EmitOneWithVelocity(velocityNoRotPs, vels[i].Value);
                    BakeAndLog("norot-" + vels[i].Key, velocityNoRotPs, cam, true);
                }
                for (int i = 0; i < vels.Length; i++)
                {
                    EmitOneWithVelocity(velocityRotPs, vels[i].Value);
                    BakeAndLog("rot90-" + vels[i].Key, velocityRotPs, cam, true);
                }
                EmitOneWithVelocity(velocityNoRotPs, new Vector3(1f, 1f, 1f));
                BakeAndLog("norot-camrot-vxyz", velocityNoRotPs, camRot, true);
                EmitOneWithVelocity(velocityNoRotPs, new Vector3(1f, 0f, 0f));
                BakeAndLog("norot-camrot-vx", velocityNoRotPs, camRot, true);
                EmitOneWithVelocity(velocityNoRotPs, Vector3.zero);
                BakeAndLog("norot-camrot-vzero", velocityNoRotPs, camRot, true);

                EmitOneWithVelocity(velocityMeshPs, new Vector3(1f, 1f, 1f));
                BakeAndLog("mesh-vxyz", velocityMeshPs, cam, false);
                EmitOneWithVelocity(velocityMeshPs, Vector3.zero);
                BakeAndLog("mesh-vzero", velocityMeshPs, cam, false);
            }
            else if (Conf.Case == "rot3d")
            {
                EmitOneAtOrigin(rot3DWorldPs);
                BakeAndLog("world", rot3DWorldPs, cam, true);

                EmitOneAtOrigin(rot3DLocalPs);
                BakeAndLog("local", rot3DLocalPs, cam, true);

                EmitOneAtOrigin(rot3DViewPs);
                BakeAndLog("view", rot3DViewPs, cam, true);
                BakeAndLog("view-camrot", rot3DViewPs, camRot, true);

                EmitOneAtOrigin(rot3DMeshPs);
                BakeAndLog("mesh-world", rot3DMeshPs, cam, false);

                EmitOneAtOrigin(rot3DMeshViewPs);
                BakeAndLog("mesh-view", rot3DMeshViewPs, cam, false);
                BakeAndLog("mesh-view-camrot", rot3DMeshViewPs, camRot, false);

                rotOverLifetime3DPs.Clear(false);
                rotOverLifetime3DPs.Emit(1);
                rotOverLifetime3DPs.Simulate(0.25f, false, false, false);
                var parts = new ParticleSystem.Particle[1];
                if (rotOverLifetime3DPs.GetParticles(parts) == 1)
                {
                    Conf.Begin("rol-rot");
                    Conf.Add("r", Conf.V(parts[0].rotation3D));
                    Conf.End();
                }
                BakeAndLog("rol", rotOverLifetime3DPs, cam, true);
            }

            Finish();
        }
    }
}

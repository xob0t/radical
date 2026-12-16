using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("particle-array")]
    public class ParticleArrayProbe : Probe
    {
        protected override void Step()
        {
            var ps = new GameObject("Emitter").AddComponent<ParticleSystem>();
            ps.Stop(false, ParticleSystemStopBehavior.StopEmittingAndClear);
            var main = ps.main;
            main.maxParticles = 4;
            ps.randomSeed = 12345;
            Conf.Begin("seed");
            Conf.Add("auto", Conf.B(ps.useAutoRandomSeed));
            Conf.Add("seed", (int)ps.randomSeed);
            Conf.Add("limit", main.maxParticles);
            Conf.End();

            ps.Simulate(0f, false, true, false);
            var parts = new ParticleSystem.Particle[3];
            for (int i = 0; i < parts.Length; i++)
            {
                parts[i].position = new Vector3(i + 1, 0, 0);
                parts[i].startLifetime = parts[i].remainingLifetime = 5;
                parts[i].startSize = 1;
                parts[i].randomSeed = (uint)(110 + i);
            }
            ps.SetParticles(parts, 3, 0);
            int read = ps.GetParticles(parts, 1, 1);
            Conf.Begin("partial");
            Conf.Add("read", read);
            Conf.Add("first", Conf.F(parts[0].position.x));
            Conf.Add("seed", (int)parts[0].randomSeed);
            Conf.Add("last", Conf.F(parts[2].position.x));
            Conf.End();

            parts[0].position = new Vector3(7, 0, 0);
            ps.SetParticles(parts, 1, 1);
            read = ps.GetParticles(parts);
            Conf.Begin("replace");
            Conf.Add("read", read);
            Conf.Add("first", Conf.F(parts[0].position.x));
            Conf.Add("next", Conf.F(parts[1].position.x));
            ps.SetParticles(parts, 0);
            Conf.Add("cleared", ps.particleCount);
            Conf.End();
            Finish();
        }
    }
}

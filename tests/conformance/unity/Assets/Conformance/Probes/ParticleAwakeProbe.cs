using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("particle-awake")]
    public class ParticleAwakeProbe : Probe
    {
        static void State(string label, ParticleSystem ps)
        {
            Conf.Begin(label);
            Conf.Add("playing", Conf.B(ps.isPlaying));
            Conf.Add("emitting", Conf.B(ps.isEmitting));
            Conf.Add("paused", Conf.B(ps.isPaused));
            Conf.Add("stopped", Conf.B(ps.isStopped));
            Conf.Add("alive", Conf.B(ps.IsAlive(false)));
            Conf.Add("tree", Conf.B(ps.IsAlive(true)));
            Conf.Add("count", ps.particleCount);
            Conf.Add("time", Conf.F(ps.time));
            Conf.End();
        }

        void Awake()
        {
            var go = new GameObject("Emitter");
            go.SetActive(false);
            var source = go.AddComponent<ParticleSystem>();
            var main = source.main;
            main.playOnAwake = true;
            var shape = source.shape;
            shape.shapeType = ParticleSystemShapeType.Sphere;
            shape.radius = 1f;
            source.useAutoRandomSeed = false;
            source.randomSeed = 12345;
            State("inactive", source);
            go.SetActive(true);
            State("activated", source);

            var a = Instantiate(source);
            var b = Instantiate(source);
            Conf.Begin("read");
            Conf.Add("sheet", Conf.B(b.textureSheetAnimation.enabled));
            Conf.Add("awake", Conf.B(b.main.playOnAwake));
            Conf.Add("emission", Conf.B(b.emission.enabled));
            Conf.Add("auto", Conf.B(b.useAutoRandomSeed));
            Conf.End();
            State("clone", b);
            a.Emit(1);
            b.Emit(1);
            var x = new ParticleSystem.Particle[1];
            var y = new ParticleSystem.Particle[1];
            Conf.Begin("fixed");
            Conf.Add("a", a.GetParticles(x));
            Conf.Add("b", b.GetParticles(y));
            Conf.Add("offset", Conf.B(x[0].position.sqrMagnitude > 0f));
            Conf.Add("sameSeed", Conf.B(x[0].randomSeed == y[0].randomSeed));
            Conf.Add("samePosition", Conf.B(Conf.V(x[0].position) == Conf.V(y[0].position)));
            Conf.End();

            go.SetActive(false);
            main.playOnAwake = false;
            go.SetActive(true);
            var parent = Instantiate(source);
            State("noPlayOnAwake", parent);
            b.transform.SetParent(parent.transform, false);
            State("withChild", parent);
        }

        protected override void Step() { Finish(); }
    }
}

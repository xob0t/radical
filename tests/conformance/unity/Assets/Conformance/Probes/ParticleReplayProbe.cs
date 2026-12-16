using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("particle-replay")]
    public class ParticleReplayProbe : Probe
    {
        public override int Frames { get { return 19; } }
        public ParticleSystem source;
        ParticleSystem running, stopped, cleared, live, early, paused;
        ParticleSystem.Particle first;
        readonly ParticleSystem.Particle[] parts = new ParticleSystem.Particle[4];

        ParticleSystem StartEmitter()
        {
            var ps = Instantiate(source);
            ps.Play(false);
            return ps;
        }

        static void Rewind(ParticleSystem ps)
        {
            ps.time = 0;
            ps.Clear(false);
        }

        void State(string label, ParticleSystem ps)
        {
            Conf.Begin(label);
            Conf.Add("frame", Frame);
            Conf.Add("time", Conf.F(ps.time));
            Conf.Add("emitting", Conf.B(ps.isEmitting));
            int n = ps.GetParticles(parts);
            Conf.Add("count", n);
            if (n > 0)
            {
                Conf.Add("sameSeed", Conf.B(parts[n - 1].randomSeed == first.randomSeed));
                Conf.Add("sameVelocity", Conf.B(Conf.V(parts[n - 1].velocity) == Conf.V(first.velocity)));
            }
            Conf.End();
        }

        protected override void Step()
        {
            if (Frame == 0)
            {
                running = StartEmitter();
                stopped = StartEmitter();
                cleared = StartEmitter();
                live = StartEmitter();
                early = StartEmitter();
                paused = StartEmitter();
            }
            if (Frame == 5)
            {
                early.Play(false);
                paused.Pause(false);
                paused.Play(false);
            }
            if (Frame == 7)
            {
                running.GetParticles(parts);
                first = parts[0];
                State("initial", running);
                State("early", early);
                State("paused", paused);
            }
            // At 11/64 s one particle is alive and the next is due in two frames.
            if (Frame == 11)
            {
                stopped.Stop(false, ParticleSystemStopBehavior.StopEmittingAndClear);
                Rewind(running);
                Rewind(stopped);
                Rewind(cleared);
                running.Play(false);
                stopped.Play(false);
                live.Play(false);
            }
            if (Frame == 11 || Frame == 13 || Frame == 18)
            {
                State("running", running);
                State("stopped", stopped);
                State("cleared", cleared);
                State("live", live);
            }
            if (Frame == 18) Finish();
        }
    }
}

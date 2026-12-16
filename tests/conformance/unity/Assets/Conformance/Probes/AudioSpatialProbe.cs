using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("audio-spatial")]
    public class AudioSpatialProbe : Probe
    {
        public AudioSource source;

        void Settings(string tag, AudioSource s)
        {
            Conf.Begin(tag);
            Conf.Add("rolloff", (int)s.rolloffMode);
            Conf.Add("velocity", (int)s.velocityUpdateMode);
            Conf.Add("doppler", Conf.F(s.dopplerLevel));
            Conf.Add("blend", Conf.F(s.spatialBlend));
            Conf.Add("spread", Conf.F(s.spread));
            Conf.Add("pan", Conf.F(s.panStereo));
            Conf.Add("min", Conf.F(s.minDistance));
            Conf.Add("max", Conf.F(s.maxDistance));
            Conf.End();
        }

        protected override void Step()
        {
            if (Frame != 0) return;
            Settings("defaults", new GameObject("Added").AddComponent<AudioSource>());
            Settings("loaded", source);
            source.rolloffMode = AudioRolloffMode.Custom;
            source.velocityUpdateMode = AudioVelocityUpdateMode.Fixed;
            source.dopplerLevel = 8;
            source.spatialBlend = 2;
            source.spread = 400;
            source.panStereo = 2;
            source.minDistance = 50;
            Settings("upper", source);
            var copy = Instantiate(source);
            source.velocityUpdateMode = AudioVelocityUpdateMode.Dynamic;
            source.maxDistance = 1;
            Settings("crossed", source);
            source.minDistance = -1;
            source.maxDistance = -1;
            source.dopplerLevel = -1;
            source.spatialBlend = -1;
            source.spread = -10;
            source.panStereo = -2;
            Settings("lower", source);
            Settings("copy", copy);
            Finish();
        }
    }
}

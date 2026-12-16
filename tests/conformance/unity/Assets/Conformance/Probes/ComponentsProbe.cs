// Source filters and a component the runtime doesn't model (AudioEchoFilter).
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("components")]
    public class ComponentsProbe : Probe
    {
        public GameObject target;

        void Log(string what, Behaviour b)
        {
            Conf.Begin(what);
            Conf.Add("found", Conf.B(b != null));
            if (b != null)
            {
                Conf.Add("type", b.GetType().FullName);
                Conf.Add("enabled", Conf.B(b.enabled));
                Conf.Add("activeAndEnabled", Conf.B(b.isActiveAndEnabled));
            }
            Conf.End();
        }

        void Settings(string tag, GameObject go)
        {
            Conf.Begin(tag);
            Conf.Add("low", Conf.F(go.GetComponent<AudioLowPassFilter>().cutoffFrequency));
            Conf.Add("high", Conf.F(go.GetComponent<AudioHighPassFilter>().cutoffFrequency));
            Conf.Add("distortion", Conf.F(go.GetComponent<AudioDistortionFilter>().distortionLevel));
            var source = go.GetComponent<AudioSource>();
            Conf.Add("bypass", Conf.B(source.bypassEffects));
            Conf.Add("listener", Conf.B(source.bypassListenerEffects));
            Conf.Add("zones", Conf.B(source.bypassReverbZones));
            Conf.Add("mix", Conf.F(source.reverbZoneMix));
            var zone = go.GetComponent<AudioReverbZone>();
            Conf.Add("min", Conf.F(zone.minDistance));
            Conf.Add("max", Conf.F(zone.maxDistance));
            Conf.End();
        }

        protected override void Step()
        {
            if (Frame != 0) return;
            var copy = Instantiate(target, target.transform.parent);
            var low = target.GetComponent<AudioLowPassFilter>();
            var high = target.GetComponent<AudioHighPassFilter>();
            Log("lowpass", low);
            Log("highpass", high);
            if (low != null) low.enabled = false;
            if (high != null) high.enabled = true;
            Log("lowpass-after", low);
            Log("highpass-after", high);
            var copyLow = copy.GetComponent<AudioLowPassFilter>();
            var copyHigh = copy.GetComponent<AudioHighPassFilter>();
            Log("copy-lowpass", copyLow);
            Log("copy-highpass", copyHigh);
            if (copyLow != null) copyLow.enabled = false;
            if (copyHigh != null) copyHigh.enabled = true;
            Log("copy-lowpass-after", copyLow);
            Log("copy-highpass-after", copyHigh);
            var echo = target.GetComponent<AudioEchoFilter>();
            Log("echo", echo);
            echo.enabled = true;
            Log("echo-after", echo);
            Log("copy-echo", copy.GetComponent<AudioEchoFilter>());
            Settings("loaded", target);
            var distortion = target.GetComponent<AudioDistortionFilter>();
            Log("distortion", distortion);
            distortion.enabled = true;
            distortion.distortionLevel = .75f;
            Log("distortion-after", distortion);
            Log("copy-distortion", copy.GetComponent<AudioDistortionFilter>());
            low.cutoffFrequency = 1234.5f;
            high.cutoffFrequency = 789;
            var source = target.GetComponent<AudioSource>();
            source.bypassEffects = false;
            source.bypassListenerEffects = false;
            source.bypassReverbZones = false;
            source.reverbZoneMix = 1.05f;
            var zone = target.GetComponent<AudioReverbZone>();
            Log("zone", zone);
            zone.enabled = true;
            zone.minDistance = 4;
            zone.maxDistance = 20;
            Log("zone-after", zone);
            Log("copy-zone", copy.GetComponent<AudioReverbZone>());
            Settings("changed", target);
            Settings("copy", copy);
            var added = new GameObject("Added");
            var addedSource = added.AddComponent<AudioSource>();
            var addedZone = added.AddComponent<AudioReverbZone>();
            var a = added.AddComponent<AudioLowPassFilter>();
            var b = added.AddComponent<AudioHighPassFilter>();
            var d = added.AddComponent<AudioDistortionFilter>();
            Settings("defaults", added);
            a.cutoffFrequency = b.cutoffFrequency = -1;
            d.distortionLevel = -1;
            addedSource.reverbZoneMix = -1;
            addedZone.minDistance = -2;
            Settings("below", added);
            a.cutoffFrequency = b.cutoffFrequency = 30000;
            d.distortionLevel = 2;
            addedSource.reverbZoneMix = 2;
            addedZone.minDistance = 24;
            addedZone.maxDistance = 8;
            Settings("above", added);
            DestroyImmediate(addedZone);
            Log("removed-zone", added.GetComponent<AudioReverbZone>());
            DestroyImmediate(a);
            Log("removed", added.GetComponent<AudioLowPassFilter>());
            DestroyImmediate(d);
            Log("removed-distortion", added.GetComponent<AudioDistortionFilter>());
            Finish();
        }
    }
}

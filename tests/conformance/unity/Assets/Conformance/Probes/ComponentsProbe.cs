// Engine components a runtime may not model: an AudioLowPassFilter (enabled in the data) and an AudioHighPassFilter
// (disabled in the data) beside an AudioSource. GetComponent<T>() finds each, enabled and isActiveAndEnabled read
// the data's state, and a write is read back; the same on an Instantiate copy, which keeps each filter's enabled state.
// A game's GetComponent<AudioLowPassFilter>() that comes back null throws on its next line.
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
            Finish();
        }
    }
}

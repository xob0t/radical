// Engine components a runtime may not model: an AudioLowPassFilter (enabled in the data) and an AudioHighPassFilter
// (disabled in the data) beside an AudioSource. GetComponent<T>() finds each, enabled and isActiveAndEnabled read
// the data's state, and a write is read back. A game's GetComponent<AudioLowPassFilter>() that comes back null throws
// on its next line.
using UnityEngine;

namespace RadicalConformance
{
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
            var low = target.GetComponent<AudioLowPassFilter>();
            var high = target.GetComponent<AudioHighPassFilter>();
            Log("lowpass", low);
            Log("highpass", high);
            if (low != null) low.enabled = false;
            if (high != null) high.enabled = true;
            Log("lowpass-after", low);
            Log("highpass-after", high);
            Finish();
        }
    }
}

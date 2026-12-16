using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("application-focus")]
    public class ApplicationFocusProbe : Probe
    {
        protected override void Step()
        {
            Conf.Line("focused=" + Conf.B(Application.isFocused));
            Finish();
        }
    }
}

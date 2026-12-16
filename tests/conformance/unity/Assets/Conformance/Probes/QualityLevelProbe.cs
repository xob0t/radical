using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("quality-level")]
    public class QualityLevelProbe : Probe
    {
        static void Select(int index, bool expensive)
        {
            QualitySettings.SetQualityLevel(index, expensive);
            Conf.Line("level " + QualitySettings.GetQualityLevel()
                      + " lights " + QualitySettings.pixelLightCount + " sync " + QualitySettings.vSyncCount);
        }

        protected override void Step()
        {
            int start = QualitySettings.GetQualityLevel();
            int last = QualitySettings.names.Length - 1;
            Conf.Line("last " + last);
            Select(0, true);
            Select(last, false);
            QualitySettings.pixelLightCount = 17;
            QualitySettings.vSyncCount = 2;
            Select(last, false);
            Select(-1, true);
            Select(last + 1, true);
            Select(start, true);
            Finish();
        }
    }
}

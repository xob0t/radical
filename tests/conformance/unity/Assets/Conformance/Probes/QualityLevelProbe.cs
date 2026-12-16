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
                      + " lights " + QualitySettings.pixelLightCount + " sync " + QualitySettings.vSyncCount
                      + " distance " + Conf.F(QualitySettings.shadowDistance)
                      + " aniso " + (int)QualitySettings.anisotropicFiltering);
            Conf.Line("cascades " + QualitySettings.shadowCascades
                      + " resolution " + (int)QualitySettings.shadowResolution
                      + " projection " + (int)QualitySettings.shadowProjection
                      + " split2 " + Conf.F(QualitySettings.shadowCascade2Split)
                      + " split4 " + Conf.V(QualitySettings.shadowCascade4Split));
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
            QualitySettings.shadowDistance = 42.5f;
            QualitySettings.shadowCascades = 2;
            QualitySettings.shadowResolution = ShadowResolution.Medium;
            QualitySettings.shadowProjection = ShadowProjection.CloseFit;
            QualitySettings.shadowCascade2Split = 0.25f;
            QualitySettings.shadowCascade4Split = new Vector3(0.1f, 0.3f, 0.6f);
            QualitySettings.anisotropicFiltering = AnisotropicFiltering.Enable;
            Select(last, false);
            Select(-1, true);
            Select(last + 1, true);
            Select(start, true);
            QualitySettings.shadowDistance = 0;
            Conf.Line("zero " + Conf.F(QualitySettings.shadowDistance));
            QualitySettings.shadowDistance = -2;
            Conf.Line("negative " + Conf.F(QualitySettings.shadowDistance));
            QualitySettings.anisotropicFiltering = (AnisotropicFiltering)(-1);
            Conf.Line("below " + (int)QualitySettings.anisotropicFiltering);
            QualitySettings.anisotropicFiltering = (AnisotropicFiltering)3;
            Conf.Line("above " + (int)QualitySettings.anisotropicFiltering);
            Finish();
        }
    }
}

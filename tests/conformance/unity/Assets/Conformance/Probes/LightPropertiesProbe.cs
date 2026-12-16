using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("light-properties")]
    public class LightPropertiesProbe : Probe
    {
        protected override void Step()
        {
            if (Frame != 0) return;
            var lamp = gameObject.AddComponent<Light>();
            lamp.enabled = false;
            lamp.type = LightType.Spot;
            lamp.spotAngle = 45f;
            lamp.color = new Color(0.25f, 0.5f, 0.75f, 0.875f);
            lamp.intensity = 2.5f;
            lamp.range = 16f;
            lamp.shadows = LightShadows.Soft;
            lamp.shadowStrength = 0.75f;
            lamp.shadowBias = 0.125f;
            lamp.shadowNormalBias = 0.375f;
            lamp.shadowNearPlane = 0.25f;

            Color c = lamp.color;
            Conf.Begin("light");
            Conf.Add("type", (int)lamp.type);
            Conf.Add("spotAngle", Conf.F(lamp.spotAngle));
            Conf.Add("color", Conf.V(new Vector3(c.r, c.g, c.b)) + "," + Conf.F(c.a));
            Conf.Add("intensity", Conf.F(lamp.intensity));
            Conf.Add("range", Conf.F(lamp.range));
            Conf.End();
            Conf.Begin("shadows");
            Conf.Add("mode", (int)lamp.shadows);
            Conf.Add("strength", Conf.F(lamp.shadowStrength));
            Conf.Add("bias", Conf.F(lamp.shadowBias));
            Conf.Add("normalBias", Conf.F(lamp.shadowNormalBias));
            Conf.Add("nearPlane", Conf.F(lamp.shadowNearPlane));
            Conf.End();

            lamp.intensity = -1f;
            lamp.range = 4f;
            Conf.Line("updated intensity=" + Conf.F(lamp.intensity) + " range=" + Conf.F(lamp.range));
            Finish();
        }
    }
}

using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("texture-volume")]
    public class TextureVolumeProbe : Probe
    {
        static void State(string phase, Texture3D volume)
        {
            Texture texture = volume;
            Conf.Begin(phase);
            Conf.Add("base", Conf.B(texture.isReadable));
            Conf.Add("volume", Conf.B(volume.isReadable));
            Conf.Add("repeat", Conf.B(texture.wrapModeW == TextureWrapMode.Repeat));
            Conf.End();
        }

        protected override void Step()
        {
            if (Frame != 0) return;
            var volume = new Texture3D(2, 1, 2, TextureFormat.Alpha8, false);
            State("created", volume);
            volume.SetPixels(new[] { Color.clear, Color.white, Color.black, Color.gray });
            volume.Apply();
            State("applied", volume);
            volume.wrapModeW = TextureWrapMode.Clamp;
            volume.SetPixel(1, 0, 1, Color.clear);
            volume.Apply(false, true);
            State("discarded", volume);
            Destroy(volume);
            Finish();
        }
    }
}

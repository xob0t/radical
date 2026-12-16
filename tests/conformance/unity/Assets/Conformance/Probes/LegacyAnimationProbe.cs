using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("legacy-animation")]
    public class LegacyAnimationProbe : Probe
    {
        Animation player;
        AnimationState slide;

        public override int Frames { get { return 16; } }

        protected override void Step()
        {
            if (Frame == 1)
            {
                player = GetComponent<Animation>();
                slide = player["LegacySlide"];
                Conf.Line("clips " + player.GetClipCount() + " " + player.clip.name + " " +
                          Conf.B(player["missing"] == null) + " " + Conf.F(slide.length));
                player.Play();
                slide.wrapMode = WrapMode.Once;
                slide.normalizedSpeed = 2;
                slide.layer = 3;
                slide.enabled = true;
                slide.blendMode = AnimationBlendMode.Additive;
                slide.weight = 0.75f;
                Conf.Line("play " + Conf.B(player.Play("LegacySlide", PlayMode.StopSameLayer)) + " " +
                          Conf.B(player.IsPlaying("LegacyRest")) + " " + Conf.F(slide.weight) + " " +
                          Conf.F(slide.speed) + " " + Conf.F(slide.normalizedSpeed) + " " + slide.layer +
                          " " + (int)slide.wrapMode + " " + (int)slide.blendMode);
            }
            if (Frame == 3) Time.timeScale = 0;
            if (Frame == 5) Time.timeScale = 1;
            if (Frame == 10) player.Play("LegacySlide", PlayMode.StopAll);
        }

        void Mark(int n) { Conf.Line("mark " + n + " " + Frame); }
        void Complete() { Conf.Line("complete " + Frame + " " + Conf.B(slide.enabled)); }

        void LateUpdate()
        {
            if (Frame < 1) return;
            // Unity leaves a very small residual weight on the frame a Once clip drops out.
            int x100 = Mathf.RoundToInt(transform.localPosition.x * 100f);
            Conf.Line("late " + Frame + " " + Conf.F(slide.time) + " " + Conf.B(slide.enabled) +
                      " " + Conf.B(player.IsPlaying("LegacyRest")) + " " + "x100=" + x100);
            if (Frame == 15) Finish();
        }
    }
}

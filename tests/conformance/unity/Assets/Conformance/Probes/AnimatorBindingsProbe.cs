using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("animator-bindings")]
    public class AnimatorBindingsProbe : Probe
    {
        public Animator first, second;
        public override int Frames { get { return 1; } }

        protected override void Step()
        {
            first.SetFloat("Speed", 2.5f);
            first.SetInteger("Mode", -3);
            first.SetBool("Ready", true);
            Conf.Begin("parameters");
            Conf.Add("layers", first.layerCount);
            Conf.Add("base", first.GetLayerIndex(first.GetLayerName(0)));
            Conf.Add("speed", Conf.F(first.GetFloat(Animator.StringToHash("Speed"))));
            Conf.Add("mode", first.GetInteger(Animator.StringToHash("Mode")));
            Conf.Add("ready", Conf.B(first.GetBool(Animator.StringToHash("Ready"))));
            Conf.End();

            AnimatorMarker marker = first.GetBehaviour<AnimatorMarker>();
            AnimatorMarker other = second.GetBehaviour<AnimatorMarker>();
            AnimatorMarker[] all = first.GetBehaviours<AnimatorMarker>();
            Conf.Begin("behaviours");
            Conf.Add("value", marker ? marker.value : -1);
            Conf.Add("count", all.Length);
            Conf.Add("same", Conf.B(all.Length == 1 && ReferenceEquals(marker, all[0])));
            Conf.Add("base", Conf.B(ReferenceEquals(marker, first.GetBehaviour<StateMachineBehaviour>())));
            if (marker) marker.value = 42;
            Conf.Add("other", other ? other.value : -1);
            Conf.End();
            Finish();
        }
    }
}

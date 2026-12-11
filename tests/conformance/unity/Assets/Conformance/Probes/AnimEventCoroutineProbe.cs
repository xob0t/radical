// An AnimationEvent naming a method that returns IEnumerator: Unity runs it as a coroutine on the receiving script
// (the body goes on past its first yield on the next frame); and StartCoroutine(string) on such a method. The event
// "Beat" fires at t = 0.25 on a looping 1 s clip (Messages.controller); its lines count frames from the event's own
// (after=), since when a state's first event fires follows the Animator's clock (the time probe's first frame).
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("anim-event-coroutine")]
    public class AnimEventCoroutineProbe : Probe
    {
        public AnimEventCoroutineTarget target;
        public static int Frame_ = -1;

        public override int Frames { get { return 40; } }

        protected override void Step()
        {
            Frame_ = Frame;
            if (Frame == 3) target.StartCoroutine("Named");
            if (Frame == 30) Finish();
        }
    }
}

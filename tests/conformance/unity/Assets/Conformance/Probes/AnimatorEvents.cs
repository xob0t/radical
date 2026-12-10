// The animator probe's AnimationEvent receiver (AnimatorProbe.cs).
using UnityEngine;

namespace RadicalConformance
{
    // On the Animator's GameObject: receives the clip's AnimationEvents.
    public class AnimatorEvents : MonoBehaviour
    {
        public void OnEvent(int id)
        {
            Conf.Begin("event");
            Conf.Add("frame", AnimatorProbe.Frame_);
            Conf.Add("id", id);
            Conf.End();
        }
    }
}

// AnimatorRotationSlot: an AnimatorController mixing a quaternion rotation clip (m_LocalRotation,
// customType=0) and an Euler rotation clip (localEulerAnglesRaw, customType=4/14) on the same child
// Transform with Write Defaults enabled. Both bindings must share one Rotation slot: playing the
// quaternion state must not be overwritten back to the rest pose by the inactive Euler state's
// Write Defaults, cross-fading between them must blend smoothly, and an unkeyed Write Defaults state
// must restore the rest rotation.
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("animator-rotation-slot")]
    public class AnimatorRotationSlotProbe : Probe
    {
        public Animator actor;
        public Transform joint;

        public override int Frames { get { return 20; } }

        protected override void Step()
        {
            switch (Frame)
            {
                case 0:
                    actor.Play("Quat", 0, 0f);
                    break;
                case 4:
                    actor.CrossFadeInFixedTime("Euler", 0.1f);
                    break;
                case 11:
                    actor.Play("Rest", 0, 0f);
                    break;
                case 14:
                    Finish();
                    break;
            }
        }

        void LateUpdate()
        {
            Quaternion q = joint.localRotation;
            if (q.w < 0f) q = new Quaternion(-q.x, -q.y, -q.z, -q.w);
            Conf.Begin("frame");
            Conf.Add("i", Frame);
            Conf.Add("z", Conf.F(q.z));
            Conf.Add("w", Conf.F(q.w));
            Conf.End();
        }
    }
}

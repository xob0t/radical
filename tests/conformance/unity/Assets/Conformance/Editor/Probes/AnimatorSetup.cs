// The animator probe (AnimatorProbe.cs): an Actor whose controller has Idle (Still), Move (Pulse: the Flag child's
// activation curve and AnimationEvents at t = 0 and 0.5) and Other states.
using UnityEditor;
using UnityEditor.Animations;
using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class AnimatorSetup
    {
        static AnimatorController Controller()
        {
            AnimationClip still = Clip("Still", 1f, 5f, 5f);
            AnimationClip pulse = Clip("Pulse", 1f, 0f, 1f);
            var active = Constant(new AnimationCurve(new Keyframe(0f, 1f), new Keyframe(0.1f, 0f), new Keyframe(1f, 0f)));
            pulse.SetCurve("Flag", typeof(GameObject), "m_IsActive", active);
            AnimationUtility.SetAnimationEvents(pulse, new[]
            {
                new AnimationEvent { time = 0f, functionName = "OnEvent", intParameter = 1 },
                new AnimationEvent { time = 0.5f, functionName = "OnEvent", intParameter = 2 },
            });
            AnimationClip other = Clip("Other", 0.5f, 10f, 20f);
            Save(still, "Still.anim");
            Save(pulse, "Pulse.anim");
            Save(other, "Other.anim");

            AnimatorController c = NewController("Probe.controller");
            AnimatorStateMachine sm = c.layers[0].stateMachine;
            AnimatorState idle = sm.AddState("Idle");
            idle.motion = still;
            sm.AddState("Move").motion = pulse;
            sm.AddState("Other").motion = other;
            sm.defaultState = idle;
            return c;
        }

        [ProbeSetup]
        static void Setup(AnimatorProbe ap)
        {
            Transform body;
            Animator actor = Actor(ap.transform, "Actor", Controller(), out body);
            actor.gameObject.AddComponent<AnimatorEvents>();
            ap.actor = actor;
            ap.body = body;
            ap.flag = Child(actor.transform, "Flag");
        }
    }
}

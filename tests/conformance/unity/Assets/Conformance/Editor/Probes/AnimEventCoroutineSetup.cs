// The anim-event-coroutine probe (AnimEventCoroutineProbe.cs): a Target whose one looping 1 s state's clip sends "Beat"
// (a coroutine) at t = 0.25.
using UnityEditor;
using UnityEditor.Animations;
using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class AnimEventCoroutineSetup
    {
        static AnimatorController BeatController()
        {
            AnimationClip beat = Clip("Beat", 1f, 0f, 0f);
            AnimationClipSettings settings = AnimationUtility.GetAnimationClipSettings(beat);
            settings.loopTime = true;
            AnimationUtility.SetAnimationClipSettings(beat, settings);
            AnimationUtility.SetAnimationEvents(beat, new[]
            {
                new AnimationEvent { time = 0.25f, functionName = "Beat", intParameter = 3 },
            });
            Save(beat, "Beat.anim");
            AnimatorController c = NewController("Beat.controller");
            AnimatorStateMachine sm = c.layers[0].stateMachine;
            AnimatorState s = sm.AddState("Beat");
            s.motion = beat;
            sm.defaultState = s;
            return c;
        }

        [ProbeSetup]
        static void Setup(AnimEventCoroutineProbe probe)
        {
            Transform body;
            Animator beat = Actor(probe.transform, "Target", BeatController(), out body);
            probe.target = beat.gameObject.AddComponent<AnimEventCoroutineTarget>();
        }
    }
}

// The animator-exit-time probe (AnimatorExitTimeProbe.cs): an Actor whose controller has Idle (Still), seven source
// states on 1 s clips (four not looping, three looping), each with an exit-time transition to Done on Go == 1.
using UnityEditor;
using UnityEditor.Animations;
using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class AnimatorExitTimeSetup
    {
        static AnimationClip Short(string name, bool loop)
        {
            AnimationClip clip = Clip(name, 1f, 0f, 1f);
            AnimationClipSettings s = AnimationUtility.GetAnimationClipSettings(clip);
            s.loopTime = loop;
            AnimationUtility.SetAnimationClipSettings(clip, s);
            Save(clip, name + ".anim");
            return clip;
        }

        static void ExitTo(AnimatorState from, AnimatorState to, float exitTime)
        {
            AnimatorStateTransition t = from.AddTransition(to);
            t.hasExitTime = true;
            t.exitTime = exitTime;
            t.hasFixedDuration = true;
            t.duration = 0f;
            t.offset = 0f;
            t.AddCondition(AnimatorConditionMode.Equals, 1f, "Go");
        }

        static AnimatorController Controller()
        {
            AnimationClip still = Clip("ExitStill", 1f, 5f, 5f);
            Save(still, "ExitStill.anim");
            AnimationClip once = Short("ExitOnce", false);
            AnimationClip loop = Short("ExitLoop", true);

            AnimatorController c = NewController("ExitTime.controller");
            c.AddParameter("Go", AnimatorControllerParameterType.Int);
            AnimatorStateMachine sm = c.layers[0].stateMachine;
            AnimatorState idle = sm.AddState("Idle");
            idle.motion = still;
            AnimatorState done = sm.AddState("Done");
            done.motion = still;
            foreach (var spec in new[] { new { n = "Once0", e = 0f, l = false }, new { n = "Once05", e = 0.5f, l = false },
                                         new { n = "Once1", e = 1f, l = false }, new { n = "Once15", e = 1.5f, l = false },
                                         new { n = "Loop05", e = 0.5f, l = true }, new { n = "Loop1", e = 1f, l = true },
                                         new { n = "Loop15", e = 1.5f, l = true } })
            {
                AnimatorState s = sm.AddState(spec.n);
                s.motion = spec.l ? loop : once;
                ExitTo(s, done, spec.e);
            }
            sm.defaultState = idle;
            return c;
        }

        [ProbeSetup]
        static void Setup(AnimatorExitTimeProbe p)
        {
            Transform body;
            p.actor = Actor(p.transform, "Actor", Controller(), out body);
        }
    }
}

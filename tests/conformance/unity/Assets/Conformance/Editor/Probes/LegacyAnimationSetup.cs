using UnityEditor;
using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class LegacyAnimationSetup
    {
        [ProbeSetup]
        static void Setup(LegacyAnimationProbe probe)
        {
            Animation a = probe.gameObject.AddComponent<Animation>();
            a.playAutomatically = false;
            var clip = new AnimationClip { name = "LegacySlide", legacy = true, wrapMode = WrapMode.Once };
            clip.SetCurve("", typeof(Transform), "localPosition.x", AnimationCurve.Linear(0, 2, 0.5f, 6));
            AnimationUtility.SetAnimationEvents(clip, new[] {
                new AnimationEvent { time = 0, functionName = "Mark", intParameter = 1 },
                new AnimationEvent { time = 0.25f, functionName = "Mark", intParameter = 2 },
                new AnimationEvent { time = 0.5f, functionName = "Complete" },
            });
            Save(clip, "LegacySlide.anim");
            var idle = new AnimationClip { name = "LegacyRest", legacy = true, wrapMode = WrapMode.Loop };
            idle.SetCurve("", typeof(Transform), "localPosition.x", AnimationCurve.Constant(0, 1, 7));
            Save(idle, "LegacyRest.anim");
            AnimationUtility.SetAnimationClips(a, new[] { idle, clip });
            a.clip = idle;
        }
    }
}

using UnityEditor;
using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class AnimatorLoopPoseSetup
    {
        [ProbeSetup]
        static void Setup(AnimatorLoopPoseProbe p)
        {
            var controller = NewController("LoopPose.controller");
            var sm = controller.layers[0].stateMachine;
            var start = Quaternion.Euler(10, 25, 4);
            var mid = Quaternion.Euler(20, -10, 60);
            var end = Quaternion.Euler(100, 40, 5);
            for (int i = 0; i < 4; ++i)
            {
                var clip = Clip("Pose" + i, 1f, 1f, 3f);
                clip.SetCurve("", typeof(Transform), "m_LocalPosition.x", AnimationCurve.Linear(0, 0, 1, 3));
                clip.SetCurve("Body", typeof(Transform), "m_LocalScale.x", AnimationCurve.EaseInOut(0, 1, 1, 3));
                for (int j = 0; j < 4; ++j)
                    clip.SetCurve("Body", typeof(Transform), "m_LocalRotation." + "xyzw"[j], new AnimationCurve(
                        new Keyframe(0, start[j]), new Keyframe(.5f, mid[j]), new Keyframe(1, end[j])));
                clip.SetCurve("Body/Euler", typeof(Transform), "localEulerAnglesRaw.y", AnimationCurve.Linear(0, 40, 1, 140));
                clip.SetCurve("Body", typeof(SpriteRenderer), "m_Color.a", AnimationCurve.Linear(0, .25f, 1, .75f));
                var settings = AnimationUtility.GetAnimationClipSettings(clip);
                settings.loopTime = (i & 1) != 0;
                settings.loopBlend = (i & 2) != 0;
                AnimationUtility.SetAnimationClipSettings(clip, settings);
                AssetDatabase.AddObjectToAsset(clip, controller);
                var state = sm.AddState(clip.name);
                state.motion = clip;
                if (i == 0) sm.defaultState = state;
            }
            p.actor = Actor(p.transform, "Actor", controller, out p.body);
            p.sprite = p.body.gameObject.AddComponent<SpriteRenderer>();
            p.euler = Child(p.body, "Euler").transform;
        }
    }
}

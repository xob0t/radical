using UnityEditor;
using UnityEditor.Animations;
using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class AnimatorCurvesSetup
    {
        [ProbeSetup]
        static void Setup(AnimatorCurvesProbe p)
        {
            var c = NewController("AnimatorCurves.controller");
            c.AddParameter(new AnimatorControllerParameter {
                name = "Output", type = AnimatorControllerParameterType.Float, defaultFloat = 2f
            });
            c.AddParameter("Mix", AnimatorControllerParameterType.Float);
            var sm = c.layers[0].stateMachine;
            var gap = Clip("Gap", 1, 0, 1);
            var ramp = Clip("Ramp", 1, 0, 1);
            var high = Clip("High", 1, 0, 1);
            ramp.SetCurve("", typeof(Animator), "Output", AnimationCurve.Linear(0, 4, 1, 8));
            high.SetCurve("", typeof(Animator), "Output", AnimationCurve.Linear(0, 12, 1, 12));
            foreach (var clip in new[] { gap, ramp, high })
            {
                AssetDatabase.AddObjectToAsset(clip, c);
                sm.AddState(clip.name).motion = clip;
            }
            var hold = sm.AddState("Hold");
            hold.motion = gap;
            hold.writeDefaultValues = false;
            var tree = new BlendTree { name = "Pair", blendType = BlendTreeType.Simple1D,
                                       blendParameter = "Mix", useAutomaticThresholds = false };
            tree.children = new [] {
                new ChildMotion { motion = ramp, threshold = 0f, timeScale = 1f },
                new ChildMotion { motion = high, threshold = 1f, timeScale = 1f }
            };
            AssetDatabase.AddObjectToAsset(tree, c);
            sm.AddState("Blend").motion = tree;
            p.actor = Actor(p.transform, "Actor", c, out _);
        }
    }
}

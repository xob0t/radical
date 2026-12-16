using UnityEditor.Animations;
using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class BlendDurationSetup
    {
        [ProbeSetup]
        static void Setup(BlendDurationProbe probe)
        {
            var c = NewController("BlendDuration.controller");
            c.AddParameter("Mix", AnimatorControllerParameterType.Float);
            c.AddParameter("Rate", AnimatorControllerParameterType.Float);
            var state = c.layers[0].stateMachine.AddState("Move");
            state.speed = 2f;
            state.speedParameter = "Rate";
            state.speedParameterActive = true;
            var a = Clip("Short", 1f, 0f, 1f);
            var b = Clip("Long", 2f, 0f, 1f);
            Save(a, "BlendShort.anim");
            Save(b, "BlendLong.anim");
            var tree = new BlendTree { name = "Travel", blendType = BlendTreeType.Simple1D,
                                       blendParameter = "Mix", useAutomaticThresholds = false };
            tree.children = new [] {
                new ChildMotion { motion = a, threshold = 0f, timeScale = 1f },
                new ChildMotion { motion = b, threshold = 1f, timeScale = 2f }
            };
            Save(tree, "BlendDuration.asset");
            state.motion = tree;
            probe.actor = Actor(probe.transform, "Runner", c, out _);
        }
    }
}

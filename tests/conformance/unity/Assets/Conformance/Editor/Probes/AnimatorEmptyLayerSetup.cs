using UnityEditor;
using UnityEditor.Animations;
using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class AnimatorEmptyLayerSetup
    {
        static Animator Build(Transform root, string name, AnimatorLayerBlendingMode mode)
        {
            var c = NewController(name + ".controller");
            var lower = Clip("Lower", 1, 4, 4);
            var upper = Clip("Upper", 1, 12, 20);
            var other = new AnimationClip { name = "Other" };
            other.SetCurve("Extra", typeof(Transform), "m_LocalPosition.x", AnimationCurve.Linear(0, 1, 1, 1));
            foreach (var clip in new[] { lower, upper, other }) AssetDatabase.AddObjectToAsset(clip, c);
            c.layers[0].stateMachine.AddState("Lower").motion = lower;
            c.AddLayer("Overlay");
            var layers = c.layers;
            layers[1].defaultWeight = 0.5f;
            layers[1].blendingMode = mode;
            c.layers = layers;
            var sm = layers[1].stateMachine;
            sm.AddState("Empty");
            sm.AddState("Hold").writeDefaultValues = false;
            sm.AddState("Upper").motion = upper;
            sm.AddState("Other").motion = other;
            var a = Actor(root, name, c, out _);
            Child(a.transform, "Extra");
            return a;
        }

        [ProbeSetup]
        static void Setup(AnimatorEmptyLayerProbe p)
        {
            p.over = Build(p.transform, "EmptyOverride", AnimatorLayerBlendingMode.Override);
            p.add = Build(p.transform, "EmptyAdditive", AnimatorLayerBlendingMode.Additive);
        }
    }
}

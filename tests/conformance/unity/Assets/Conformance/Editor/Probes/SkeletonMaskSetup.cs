using UnityEditor.Animations;
using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class SkeletonMaskSetup
    {
        static AnimationClip Motion(string name, float start, float end)
        {
            var clip = new AnimationClip { name = name };
            foreach (string path in new[] { "Body", "Body/Tip", "Body/Other", "Extra" })
                clip.SetCurve(path, typeof(Transform), "m_LocalPosition.x", AnimationCurve.Linear(0, start, 1, end));
            Save(clip, name + ".anim");
            return clip;
        }

        [ProbeSetup]
        static void Setup(SkeletonMaskProbe probe)
        {
            var mask = new AvatarMask { transformCount = 4 };
            string[] paths = { "", "Body", "Body/Tip", "Body/Other" };
            for (int i = 0; i < paths.Length; ++i)
            {
                mask.SetTransformPath(i, paths[i]);
                mask.SetTransformActive(i, i == 0 || i == 2);
            }
            Save(mask, "Skeleton.mask");
            var c = NewController("Skeleton.controller");
            c.AddLayer("Override");
            c.AddLayer("Additive");
            var layers = c.layers;
            layers[1].avatarMask = layers[2].avatarMask = mask;
            layers[2].blendingMode = AnimatorLayerBlendingMode.Additive;
            c.layers = layers;
            layers[0].stateMachine.AddState("BasePose").motion = Motion("SkeletonBase", 2, 2);
            var upper = Motion("SkeletonUpper", 8, 16);
            layers[1].stateMachine.AddState("Replace").motion = upper;
            layers[2].stateMachine.AddState("Add").motion = upper;
            probe.actor = Actor(probe.transform, "Rig", c, out probe.body);
            probe.tip = Child(probe.body, "Tip").transform;
            probe.other = Child(probe.body, "Other").transform;
            probe.extra = Child(probe.actor.transform, "Extra").transform;

            var single = NewController("MaskedBase.controller");
            layers = single.layers;
            layers[0].avatarMask = mask;
            single.layers = layers;
            layers[0].stateMachine.AddState("Single").motion = upper;
            probe.single = Actor(probe.transform, "Single", single, out probe.singleBody);
            probe.singleTip = Child(probe.singleBody, "Tip").transform;
        }
    }
}

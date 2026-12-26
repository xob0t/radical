using System.Collections.Generic;
using UnityEditor;
using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class HumanoidSetup
    {
        [ProbeSetup]
        static void Setup(HumanoidProbe p)
        {
            var root = new GameObject("Rig");
            var bones = new Transform[55];
            var human = new List<HumanBone>();
            void Bone(int id, int parent, float x, float y, float z = 0)
            {
                var t = Child(parent < 0 ? root.transform : bones[parent], "Joint" + id).transform;
                t.localPosition = new Vector3(x, y, z);
                bones[id] = t;
                human.Add(new HumanBone { boneName = t.name, humanName = HumanTrait.BoneName[id],
                    limit = new HumanLimit { useDefaultValues = true } });
            }
            Bone(0, -1, 0, 1, 0);
            Bone(7, 0, 0, .15f);
            Bone(8, 7, 0, .17f);
            Bone(54, 8, 0, .1f);
            Bone(9, 54, 0, .13f);
            Bone(10, 9, 0, .12f);
            Bone(23, 10, 0, .03f, .06f);
            for (int i = 0; i < 2; i++)
            {
                float s = i == 0 ? -1 : 1;
                Bone(1+i, 0, s*.1f, -.05f);
                Bone(3+i, 1+i, 0, -.45f, .02f);
                Bone(5+i, 3+i, 0, -.43f, -.02f);
                Bone(19+i, 5+i, 0, -.04f, .14f);
                Bone(11+i, 54, s*.05f, .07f);
                Bone(13+i, 11+i, s*.16f, 0);
                Bone(15+i, 13+i, s*.29f, 0, -.03f);
                Bone(17+i, 15+i, s*.26f, 0, .03f);
                Bone(21+i, 10, s*.035f, .07f, .08f);
                for (int f = 0; f < 5; f++)
                {
                    int a = 24 + 15*i + 3*f;
                    Bone(a, 17+i, s*(f == 0 ? .04f : .09f), 0, (.025f * (2-f)));
                    Bone(a+1, a, s*.04f, 0);
                    Bone(a+2, a+1, s*.03f, 0);
                }
            }
            var skeleton = new List<SkeletonBone>();
            foreach (var t in root.GetComponentsInChildren<Transform>())
                skeleton.Add(new SkeletonBone { name = t.name, position = t.localPosition,
                    rotation = t.localRotation, scale = t.localScale });
            var avatar = AvatarBuilder.BuildHumanAvatar(root, new HumanDescription {
                human = human.ToArray(), skeleton = skeleton.ToArray(), upperArmTwist = .5f,
                lowerArmTwist = .5f, upperLegTwist = .5f, lowerLegTwist = .5f,
                armStretch = .05f, legStretch = .05f });
            if (!avatar.isValid || !avatar.isHuman) throw new System.Exception("Invalid probe avatar");
            Save(avatar, "Rig.asset");
            var controller = NewController("Human.controller");
            var clip = new AnimationClip { name = "Muscles" };
            void Curve(string name, float start, float end)
            {
                clip.SetCurve("", typeof(Animator), name, AnimationCurve.Linear(0, start, 1, end));
            }
            Curve("RootT.x", 0, .1f);
            Curve("RootT.y", 1, .95f);
            Curve("RootT.z", 0, -.05f);
            Curve("RootQ.x", 0, 0);
            Curve("RootQ.y", 0, .2f);
            Curve("RootQ.z", 0, 0);
            Curve("RootQ.w", 1, .9797959f);
            for (int i = 0; i < 95; i++)
            {
                string name = HumanTrait.MuscleName[i];
                if (i >= 55)
                {
                    string[] parts = name.Split(' ');
                    name = parts[0] + "Hand." + parts[1] + "." + string.Join(" ", parts, 2, parts.Length-2);
                }
                Curve(name, 0, (i % 5 - 2) * .2f);
            }
            AssetDatabase.AddObjectToAsset(clip, controller);
            var layers = controller.layers;
            layers[0].iKPass = true;
            controller.layers = layers;
            var sm = layers[0].stateMachine;
            var baked = Object.Instantiate(clip);
            baked.name = "Baked";
            var settings = AnimationUtility.GetAnimationClipSettings(baked);
            settings.loopBlendOrientation = settings.loopBlendPositionY = settings.loopBlendPositionXZ = true;
            AnimationUtility.SetAnimationClipSettings(baked, settings);
            AssetDatabase.AddObjectToAsset(baked, controller);
            sm.AddState("Baked").motion = baked;
            sm.defaultState = sm.AddState("Muscles");
            sm.defaultState.motion = clip;
            root.transform.SetParent(p.transform, false);
            p.actor = root.AddComponent<Animator>();
            p.ik = root.AddComponent<HumanoidIK>();
            p.ik.actor = p.actor;
            p.actor.avatar = avatar;
            p.actor.runtimeAnimatorController = controller;
            p.actor.cullingMode = AnimatorCullingMode.AlwaysAnimate;
        }
    }
}

using UnityEditor;
using UnityEditor.Animations;
using UnityEngine;
using UnityEngine.Playables;
using UnityEngine.Timeline;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class AnimatorEulerOrderSetup
    {
        static readonly string[] Names = { "localEulerAnglesRaw", "localEulerAngles", "localEulerAnglesBaked" };
        static readonly Vector3 A = new Vector3(-15.93f, 79.484f, 165.927f);
        static readonly Vector3 B = new Vector3(30, 60, 90);

        static AnimationClip Make(string name, int property, Vector3 start, Vector3 end,
                                  bool legacy = false, int order = -1)
        {
            var clip = new AnimationClip { name = name, legacy = legacy };
            for (int j = 0; j < 3; ++j)
                clip.SetCurve("Body", typeof(Transform), Names[property] + "." + "xyz"[j],
                              AnimationCurve.Linear(0, start[j], 1, end[j]));
            if (order >= 0)
            {
                var so = new SerializedObject(clip);
                so.FindProperty("m_EulerCurves").GetArrayElementAtIndex(0)
                  .FindPropertyRelative("curve.m_RotationOrder").intValue = order;
                so.ApplyModifiedPropertiesWithoutUndo();
            }
            Save(clip, name + ".anim");
            return clip;
        }

        [ProbeSetup]
        static void Setup(AnimatorEulerOrderProbe p)
        {
            p.actors = new Animator[13];
            for (int i = 0; i < p.actors.Length; ++i)
            {
                string name = "Order" + i;
                var controller = NewController(name + ".controller");
                var v = i == 8 ? B : i == 9 ? new Vector3(45, -70, 120) : A;
                var clip = Make(name, i == 7 ? 2 : 0, v, i == 12 ? B : v, false, i < 6 ? i : i >= 10 ? 0 : -1);
                if (i == 12)
                {
                    var settings = AnimationUtility.GetAnimationClipSettings(clip);
                    settings.loopTime = settings.loopBlend = true;
                    AnimationUtility.SetAnimationClipSettings(clip, settings);
                }
                controller.layers[0].stateMachine.AddState("Pose").motion = clip;
                if (i == 10 || i == 11)
                {
                    controller.AddLayer("Upper");
                    var layers = controller.layers;
                    layers[1].defaultWeight = .5f;
                    if (i == 11) layers[1].blendingMode = AnimatorLayerBlendingMode.Additive;
                    var upper = layers[1].stateMachine.AddState("Upper");
                    upper.motion = Make(name + "Top", 0, B, i == 11 ? A : B, false, 0);
                    controller.layers = layers;
                }
                Transform body;
                p.actors[i] = Actor(p.transform, name, controller, out body);
            }
            p.legacy = new Animation[4];
            for (int i = 0; i < 4; ++i)
            {
                var go = Child(p.transform, "Old" + i);
                Child(go.transform, "Body");
                var anim = go.AddComponent<Animation>();
                var clip = Make("OldOrder" + i, i % 3, A, A, true, i == 3 ? 0 : -1);
                anim.AddClip(clip, clip.name);
                anim.clip = clip;
                p.legacy[i] = anim;
            }
            var actor = Actor(p.transform, "Track", null, out p.timelineBody);
            var asset = ScriptableObject.CreateInstance<TimelineAsset>();
            Save(asset, "OrderTimeline.playable");
            var track = asset.CreateTrack<AnimationTrack>(null, "Rotation");
            track.CreateClip(Make("TrackOrder", 0, A, A, false, 0));
            p.director = actor.gameObject.AddComponent<PlayableDirector>();
            p.director.playOnAwake = false;
            p.director.playableAsset = asset;
            p.director.SetGenericBinding(track, actor);
        }
    }
}

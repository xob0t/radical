using UnityEditor;
using UnityEditor.Animations;
using UnityEngine;
using UnityEngine.Playables;
using UnityEngine.Timeline;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class TimelineRebindHandoffSetup
    {
        static void SetSpriteCurve(AnimationClip clip, string path, Sprite sprite, float len)
        {
            var binding = EditorCurveBinding.PPtrCurve(path, typeof(SpriteRenderer), "m_Sprite");
            AnimationUtility.SetObjectReferenceCurve(clip, binding, new[]
            {
                new ObjectReferenceKeyframe { time = 0f, value = sprite },
                new ObjectReferenceKeyframe { time = len, value = sprite },
            });
        }

        [ProbeSetup]
        static void Setup(TimelineRebindHandoffProbe p)
        {
            // ---- Handoff fixture ----
            {
                p.handoffRoot = Child(p.transform, "HandoffRoot");
                p.handoffRoot.SetActive(false);

                var tex = new Texture2D(4, 4, TextureFormat.RGBA32, false) { name = "RebindHandoffTex" };
                Save(tex, "RebindHandoffTex.asset");
                p.sprIdle = Sprite.Create(tex, new Rect(0, 0, 4, 4), new Vector2(0.5f, 0.5f));
                p.sprIdle.name = "SprIdle";
                Save(p.sprIdle, "RebindHandoffSprIdle.asset");
                p.sprDead = Sprite.Create(tex, new Rect(0, 0, 4, 4), new Vector2(0.5f, 0.5f));
                p.sprDead.name = "SprDead";
                Save(p.sprDead, "RebindHandoffSprDead.asset");

                var c = NewController("TimelineRebindHandoff.controller");

                var idleClip = new AnimationClip { name = "RHIdle" };
                idleClip.SetCurve("Art", typeof(Transform), "m_LocalPosition.x", AnimationCurve.Constant(0f, 1f, 10f));
                idleClip.SetCurve("Untouched", typeof(Transform), "m_LocalPosition.x", AnimationCurve.Constant(0f, 1f, 10f));
                SetSpriteCurve(idleClip, "Art", p.sprIdle, 1f);
                AssetDatabase.AddObjectToAsset(idleClip, c);

                var deadOtherClip = new AnimationClip { name = "RHDeadOther" };
                deadOtherClip.SetCurve("Other", typeof(Transform), "m_LocalPosition.x", AnimationCurve.Constant(0f, 1f, 5f));
                AssetDatabase.AddObjectToAsset(deadOtherClip, c);

                var deadEmptyClip = new AnimationClip { name = "RHDeadEmpty" };
                AssetDatabase.AddObjectToAsset(deadEmptyClip, c);

                var sm = c.layers[0].stateMachine;
                var stDeadEmpty = sm.AddState("DeadEmpty");
                stDeadEmpty.writeDefaultValues = true;
                stDeadEmpty.motion = deadEmptyClip;
                sm.defaultState = stDeadEmpty;

                var stIdle = sm.AddState("Idle");
                stIdle.writeDefaultValues = true;
                stIdle.motion = idleClip;

                var stDeadOther = sm.AddState("DeadOther");
                stDeadOther.writeDefaultValues = true;
                stDeadOther.motion = deadOtherClip;

                Transform unusedBody;
                p.actor = Actor(p.handoffRoot.transform, "Actor", c, out unusedBody);
                p.art = Child(p.actor.transform, "Art").transform;
                p.artRenderer = p.art.gameObject.AddComponent<SpriteRenderer>();
                p.artRenderer.sprite = p.sprIdle;
                p.untouched = Child(p.actor.transform, "Untouched").transform;
                p.untouched.localPosition = new Vector3(1f, 0f, 0f);
                p.other = Child(p.actor.transform, "Other").transform;

                var tlClip = new AnimationClip { name = "RHTlPose" };
                tlClip.SetCurve("Art", typeof(Transform), "m_LocalPosition.x", AnimationCurve.Constant(0f, 0.2f, 2f));
                tlClip.SetCurve("Art", typeof(SpriteRenderer), "m_Color.a", AnimationCurve.Constant(0f, 0.2f, 0.25f));
                SetSpriteCurve(tlClip, "Art", p.sprDead, 0.2f);
                Save(tlClip, "RHTlPose.anim");

                var t = ScriptableObject.CreateInstance<TimelineAsset>();
                t.name = "TimelineRebindHandoff";
                Save(t, "TimelineRebindHandoff.playable");
                p.track = t.CreateTrack<AnimationTrack>(null, "Actor");
                var clip = p.track.CreateClip(tlClip);
                clip.start = 0.0;
                clip.duration = 0.2;
                ((AnimationPlayableAsset)clip.asset).removeStartOffset = false;
                EditorUtility.SetDirty(t);

                p.director = p.handoffRoot.AddComponent<PlayableDirector>();
                p.director.playableAsset = t;
                p.director.playOnAwake = false;
                p.director.extrapolationMode = DirectorWrapMode.None;
                p.director.timeUpdateMode = DirectorUpdateMode.GameTime;
                p.director.SetGenericBinding(p.track, p.actor);
            }

            // ---- Surgical rebind fixture ----
            {
                p.surgicalRoot = Child(p.transform, "SurgicalRoot");
                p.surgicalRoot.SetActive(false);

                p.actorA = Actor(p.surgicalRoot.transform, "ActorA", null, out p.bodyA);
                Animator actorB = Actor(p.surgicalRoot.transform, "ActorB", null, out p.bodyB);
                p.bodyB.localPosition = new Vector3(1f, 0f, 0f);

                p.prop = Child(p.surgicalRoot.transform, "Prop");
                p.prop.SetActive(false);

                var clipA = Clip("RHSurgA", 1f, 0f, 4f);
                Save(clipA, "RHSurgA.anim");
                var clipB1 = Clip("RHSurgB1", 0.2f, 5f, 5f);
                Save(clipB1, "RHSurgB1.anim");
                var clipB2 = Clip("RHSurgB2", 0.6f, 8f, 8f);
                Save(clipB2, "RHSurgB2.anim");

                var t = ScriptableObject.CreateInstance<TimelineAsset>();
                t.name = "TimelineSurgicalRebind";
                Save(t, "TimelineSurgicalRebind.playable");

                p.trackA = t.CreateTrack<AnimationTrack>(null, "TrackA");
                var ca = p.trackA.CreateClip(clipA);
                ca.start = 0.0;
                ca.duration = 1.0;

                p.trackB = t.CreateTrack<AnimationTrack>(null, "TrackB");
                var cb1 = p.trackB.CreateClip(clipB1);
                cb1.start = 0.0;
                cb1.duration = 0.2;
                var cb2 = p.trackB.CreateClip(clipB2);
                cb2.start = 0.4;
                cb2.duration = 0.6;
                var preField = typeof(TimelineClip).GetField("m_PreExtrapolationMode",
                    System.Reflection.BindingFlags.Instance | System.Reflection.BindingFlags.NonPublic);
                var postField = typeof(TimelineClip).GetField("m_PostExtrapolationMode",
                    System.Reflection.BindingFlags.Instance | System.Reflection.BindingFlags.NonPublic);
                preField.SetValue(cb1, TimelineClip.ClipExtrapolation.None);
                postField.SetValue(cb1, TimelineClip.ClipExtrapolation.None);
                preField.SetValue(cb2, TimelineClip.ClipExtrapolation.None);
                postField.SetValue(cb2, TimelineClip.ClipExtrapolation.None);

                var actTrack = t.CreateTrack<ActivationTrack>(null, "Act");
                actTrack.postPlaybackState = ActivationTrack.PostPlaybackState.Revert;
                var ac = actTrack.CreateDefaultClip();
                ac.start = 0.0;
                ac.duration = 1.0;

                EditorUtility.SetDirty(t);

                p.surgicalDirector = p.surgicalRoot.AddComponent<PlayableDirector>();
                p.surgicalDirector.playableAsset = t;
                p.surgicalDirector.playOnAwake = false;
                p.surgicalDirector.extrapolationMode = DirectorWrapMode.Hold;
                p.surgicalDirector.timeUpdateMode = DirectorUpdateMode.GameTime;
                p.surgicalDirector.SetGenericBinding(p.trackA, p.actorA);
                p.surgicalDirector.SetGenericBinding(p.trackB, actorB);
                p.surgicalDirector.SetGenericBinding(actTrack, p.prop);
            }
        }
    }
}

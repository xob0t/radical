using UnityEngine;
using UnityEngine.Playables;
using UnityEngine.Timeline;
using UnityEditor;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class TimelineHandoffSetup
    {
        [ProbeSetup]
        static void Setup(TimelineHandoffProbe p)
        {
            var c = NewController("TimelineHandoff.controller");
            // The idle state has no motion. A different state binds both transforms, but only
            // the track animates the renderer. This distinguishes who owns each default.
            var other = new AnimationClip();
            other.name = "Other";
            other.SetCurve("", typeof(Transform), "m_LocalPosition.x", AnimationCurve.Constant(0f, 1f, 12f));
            other.SetCurve("Art", typeof(Transform), "m_LocalPosition.x", AnimationCurve.Constant(0f, 1f, 13f));
            AssetDatabase.AddObjectToAsset(other, c);
            var sm = c.layers[0].stateMachine;
            sm.defaultState = sm.AddState("Stay");
            sm.AddState("Other").motion = other;
            Transform body;
            p.actor = Actor(p.transform, "Actor", c, out body);
            p.body = Child(p.actor.transform, "Art").transform;
            var motion = new AnimationClip();
            motion.name = "Move";
            motion.SetCurve("", typeof(Transform), "m_LocalPosition.x",
                new AnimationCurve(new Keyframe(0f, 0f), new Keyframe(0.3f, 3f), new Keyframe(1f, 3f)));
            p.art = p.body.gameObject.AddComponent<SpriteRenderer>();
            motion.SetCurve("Art", typeof(SpriteRenderer), "m_Color.a", AnimationCurve.Constant(0f, 1f, 0.25f));
            motion.SetCurve("Art", typeof(Transform), "m_LocalPosition.x", AnimationCurve.Constant(0f, 1f, 2f));
            Save(motion, "Move.anim");
            var t = ScriptableObject.CreateInstance<TimelineAsset>();
            t.name = "TimelineHandoff";
            Save(t, "TimelineHandoff.playable");
            p.track = t.CreateTrack<AnimationTrack>(null, "Actor");
            var clip = p.track.CreateClip(motion);
            clip.start = 0;
            ((AnimationPlayableAsset)clip.asset).removeStartOffset = false;
            clip.duration = 1;
            EditorUtility.SetDirty(t);
            p.director = p.gameObject.AddComponent<PlayableDirector>();
            p.director.playableAsset = t;
            p.director.playOnAwake = false;
            p.director.extrapolationMode = DirectorWrapMode.Hold;
            p.director.SetGenericBinding(p.track, p.actor);
        }
    }
}

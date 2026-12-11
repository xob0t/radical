// The timeline probe (TimelineProbe.cs): actors driven by directors of a 1 s clip (Slide) and of a 59/60 s one
// (SlideOdd, whose end isn't on the 0.02 s frame grid, so the frame crossing it overshoots), one with an ActivationTrack.
using UnityEditor;
using UnityEngine;
using UnityEngine.Playables;
using UnityEngine.Timeline;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class TimelineSetup
    {
        static TimelineAsset Timeline(string name, AnimationClip clip)
        {
            var t = ScriptableObject.CreateInstance<TimelineAsset>();
            t.name = name;
            Save(t, name + ".playable");
            AnimationTrack track = t.CreateTrack<AnimationTrack>(null, "Body");
            TimelineClip c = track.CreateClip(clip);
            c.start = 0;
            c.duration = clip.length;
            EditorUtility.SetDirty(t);
            return t;
        }

        static PlayableDirector Director(GameObject go, TimelineAsset t, Animator bound, bool playOnAwake,
                                         DirectorWrapMode wrap)
        {
            PlayableDirector d = go.AddComponent<PlayableDirector>();
            d.playableAsset = t;
            d.playOnAwake = playOnAwake;
            d.extrapolationMode = wrap;
            d.timeUpdateMode = DirectorUpdateMode.GameTime;
            foreach (PlayableBinding b in t.outputs)
                d.SetGenericBinding(b.sourceObject, bound);
            return d;
        }

        [ProbeSetup]
        static void Setup(TimelineProbe tp)
        {
            AnimationClip slide = Clip("Slide", 1f, 0f, 2f);
            Save(slide, "Slide.anim");
            AnimationClip slideOdd = Clip("SlideOdd", 59f / 60f, 0f, 2f);
            Save(slideOdd, "SlideOdd.anim");

            Transform tl = tp.transform;
            Animator manual = Actor(tl, "Manual", null, out tp.manualBody);
            Animator auto = Actor(tl, "Auto", null, out tp.autoBody);
            Animator chained = Actor(tl, "Chained", null, out tp.chainedBody);
            tp.manual = Director(manual.gameObject, Timeline("ManualTimeline", slide), manual, false, DirectorWrapMode.Hold);
            tp.auto = Director(auto.gameObject, Timeline("AutoTimeline", slide), auto, true, DirectorWrapMode.None);
            tp.chained = Director(chained.gameObject, Timeline("ChainedTimeline", slide), chained, false,
                                  DirectorWrapMode.None);
            Animator odd = Actor(tl, "Odd", null, out tp.oddBody);
            Animator oddChained = Actor(tl, "OddChained", null, out tp.oddChainedBody);
            tp.odd = Director(odd.gameObject, Timeline("OddTimeline", slideOdd), odd, true, DirectorWrapMode.None);
            tp.oddChained = Director(oddChained.gameObject, Timeline("OddChainedTimeline", slideOdd), oddChained, false,
                                     DirectorWrapMode.None);
            // As odd, plus an ActivationTrack (a child switched on for the first 0.5 s): Unity stops a None timeline
            // with one on the update it reaches its end.
            Animator act = Actor(tl, "Act", null, out tp.actBody);
            Animator actChained = Actor(tl, "ActChained", null, out tp.actChainedBody);
            TimelineAsset actTimeline = Timeline("ActTimeline", slideOdd);
            ActivationTrack activation = actTimeline.CreateTrack<ActivationTrack>(null, "Activation");
            TimelineClip shown = activation.CreateDefaultClip();
            shown.start = 0;
            shown.duration = 0.5;
            EditorUtility.SetDirty(actTimeline);
            tp.act = Director(act.gameObject, actTimeline, act, true, DirectorWrapMode.None);
            tp.act.SetGenericBinding(activation, Child(act.transform, "Shown"));
            tp.actChained = Director(actChained.gameObject, Timeline("ActChainedTimeline", slideOdd), actChained, false,
                                     DirectorWrapMode.None);
        }
    }
}

// AnimationTrack infinite clip (m_InfiniteClip) duration, empty-clip handling, m_InfiniteClipTimeOffset,
// and inClipMode precedence (Unity TimeUtility.GetAnimationClipLength & AnimationTrack.GetSequenceTime).
using UnityEngine;
using UnityEngine.Playables;

namespace RadicalConformance
{
    [ConformanceProbe("timeline-infinite-clip")]
    public class TimelineInfiniteClipProbe : Probe
    {
        // Case "float-round-up": 55/60s infinite clip + ActivationTrack(LeaveAsIs) ending at 55.0/60.0,
        // plus two stopped directors checking duration for 2186/60s @ 60fps and 29/24s @ 24fps.
        public GameObject roundRoot;
        public PlayableDirector roundDirector, longDirector, fps24Director;
        public GameObject roundTarget;
        public Transform roundBody;

        // Case "empty": empty infinite clip (length 1.0f, no curves/events) + 0.5s ActivationTrack(LeaveAsIs).
        public GameObject emptyRoot;
        public PlayableDirector emptyDirector;
        public AnimationClip emptyClip;
        public GameObject emptyTarget;
        public Transform emptyBody;

        // Case "time-offset": 0.5s infinite clip with m_InfiniteClipTimeOffset = 0.3.
        public GameObject offsetRoot;
        public PlayableDirector offsetDirector;
        public Transform offsetBody;

        // Case "in-clip-mode": AnimationTrack with 1 clip (null m_Clip, 0.4s) AND a non-empty 1.0s m_InfiniteClip.
        public GameObject clipModeRoot;
        public PlayableDirector clipModeDirector;
        public Transform clipModeBody;

        // Case "muted-group": muted GroupTrack with a 2.0s child m_InfiniteClip and a 2.5s child m_Curves
        // alongside a 1.0s ActivationTrack(LeaveAsIs).
        public GameObject mutedGroupRoot;
        public PlayableDirector mutedGroupDirector;
        public GameObject mutedGroupTarget;
        public Transform mutedGroupBody;

        // Case "muted-parent-override": muted parent AnimationTrack (2.0s m_InfiniteClip) with an unmuted
        // override child AnimationTrack (1.0s m_InfiniteClip).
        public GameObject mutedParentRoot;
        public PlayableDirector mutedParentDirector;
        public Transform mutedParentBody;

        // Case "muted-parent-empty-override": muted parent AnimationTrack with empty unmuted override children
        // (one with no clips/infinite clip, one with an empty 1.5s m_InfiniteClip) on an Animator driven by a
        // RuntimeAnimatorController, alongside a 1.0s ActivationTrack(LeaveAsIs).
        public GameObject emptyOverrideRoot;
        public PlayableDirector emptyOverrideDirector;
        public GameObject emptyOverrideTarget;
        public Transform emptyOverrideBody;

        public override int Frames { get { return 65; } }

        int MaxFrame()
        {
            if (Conf.Case == "float-round-up" || Conf.Case == "muted-parent-empty-override") return 55;
            if (Conf.Case == "muted-group" || Conf.Case == "muted-parent-override") return 60;
            if (Conf.Case == "time-offset") return 46;
            return 35;
        }

        void Hook(PlayableDirector d, string who)
        {
            d.stopped += _ =>
            {
                Conf.Begin("event");
                Conf.Add("f", Frame);
                Conf.Add("what", "stopped");
                Conf.Add("who", who);
                Conf.Add("t", Conf.D(d.time));
                Conf.Add("st", d.state == PlayState.Playing ? "play" : "pause");
                Conf.End();
            };
        }

        void Awake()
        {
            if (Conf.Case == "float-round-up")
            {
                Hook(roundDirector, "round");
                roundRoot.SetActive(true);
            }
            else if (Conf.Case == "empty")
            {
                Hook(emptyDirector, "empty");
                emptyRoot.SetActive(true);
            }
            else if (Conf.Case == "time-offset")
            {
                Hook(offsetDirector, "offset");
                offsetRoot.SetActive(true);
            }
            else if (Conf.Case == "in-clip-mode")
            {
                Hook(clipModeDirector, "clipMode");
                clipModeRoot.SetActive(true);
            }
            else if (Conf.Case == "muted-group")
            {
                Hook(mutedGroupDirector, "mutedGroup");
                mutedGroupRoot.SetActive(true);
            }
            else if (Conf.Case == "muted-parent-override")
            {
                Hook(mutedParentDirector, "mutedParent");
                mutedParentRoot.SetActive(true);
            }
            else if (Conf.Case == "muted-parent-empty-override")
            {
                Hook(emptyOverrideDirector, "emptyOverride");
                emptyOverrideRoot.SetActive(true);
            }
        }

        protected override void Step()
        {
            if (Frame == 0)
            {
                Conf.Begin("init");
                if (Conf.Case == "float-round-up")
                {
                    Conf.Add("roundDur", Conf.D(roundDirector.duration));
                    Conf.Add("longDur", Conf.D(longDirector.duration));
                    Conf.Add("fps24Dur", Conf.D(fps24Director.duration));
                }
                else if (Conf.Case == "empty")
                {
                    Conf.Add("clipEmpty", emptyClip.empty ? 1 : 0);
                    Conf.Add("clipLen", Conf.F(emptyClip.length));
                    Conf.Add("emptyDur", Conf.D(emptyDirector.duration));
                }
                else if (Conf.Case == "time-offset")
                {
                    Conf.Add("offsetDur", Conf.D(offsetDirector.duration));
                }
                else if (Conf.Case == "in-clip-mode")
                {
                    Conf.Add("clipModeDur", Conf.D(clipModeDirector.duration));
                }
                else if (Conf.Case == "muted-group")
                {
                    Conf.Add("mutedGroupDur", Conf.D(mutedGroupDirector.duration));
                }
                else if (Conf.Case == "muted-parent-override")
                {
                    Conf.Add("mutedParentDur", Conf.D(mutedParentDirector.duration));
                }
                else if (Conf.Case == "muted-parent-empty-override")
                {
                    Conf.Add("emptyOverrideDur", Conf.D(emptyOverrideDirector.duration));
                }
                Conf.End();
            }
            if (Frame >= MaxFrame()) Finish();
        }

        void LateUpdate()
        {
            Conf.Begin("frame");
            Conf.Add("i", Frame);
            if (Conf.Case == "float-round-up")
            {
                Conf.Add("t", Conf.D(roundDirector.time));
                Conf.Add("st", roundDirector.state == PlayState.Playing ? "play" : "pause");
                Conf.Add("act", roundTarget.activeSelf ? 1 : 0);
                Conf.Add("x", Conf.F(roundBody.localPosition.x));
            }
            else if (Conf.Case == "empty")
            {
                Conf.Add("t", Conf.D(emptyDirector.time));
                Conf.Add("st", emptyDirector.state == PlayState.Playing ? "play" : "pause");
                Conf.Add("act", emptyTarget.activeSelf ? 1 : 0);
                Conf.Add("x", Conf.F(emptyBody.localPosition.x));
            }
            else if (Conf.Case == "time-offset")
            {
                Conf.Add("t", Conf.D(offsetDirector.time));
                Conf.Add("st", offsetDirector.state == PlayState.Playing ? "play" : "pause");
                Conf.Add("x", Conf.F(offsetBody.localPosition.x));
            }
            else if (Conf.Case == "in-clip-mode")
            {
                Conf.Add("t", Conf.D(clipModeDirector.time));
                Conf.Add("st", clipModeDirector.state == PlayState.Playing ? "play" : "pause");
                Conf.Add("x", Conf.F(clipModeBody.localPosition.x));
            }
            else if (Conf.Case == "muted-group")
            {
                Conf.Add("t", Conf.D(mutedGroupDirector.time));
                Conf.Add("st", mutedGroupDirector.state == PlayState.Playing ? "play" : "pause");
                Conf.Add("act", mutedGroupTarget.activeSelf ? 1 : 0);
                Conf.Add("x", Conf.F(mutedGroupBody.localPosition.x));
            }
            else if (Conf.Case == "muted-parent-override")
            {
                Conf.Add("t", Conf.D(mutedParentDirector.time));
                Conf.Add("st", mutedParentDirector.state == PlayState.Playing ? "play" : "pause");
                Conf.Add("x", Conf.F(mutedParentBody.localPosition.x));
            }
            else if (Conf.Case == "muted-parent-empty-override")
            {
                Conf.Add("t", Conf.D(emptyOverrideDirector.time));
                Conf.Add("st", emptyOverrideDirector.state == PlayState.Playing ? "play" : "pause");
                Conf.Add("act", emptyOverrideTarget.activeSelf ? 1 : 0);
                Conf.Add("x", Conf.F(emptyOverrideBody.localPosition.x));
            }
            Conf.End();
        }
    }
}

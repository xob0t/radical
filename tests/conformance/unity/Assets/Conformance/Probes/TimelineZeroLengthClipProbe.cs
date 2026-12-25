// AnimationTrack zero-length (single-keyframe / constant-pose) non-empty AnimationClips:
// AnimationPlayableAsset sequence, m_InfiniteClip (paired and sole-track), and pre/post extrapolation.
using UnityEngine;
using UnityEngine.Playables;

namespace RadicalConformance
{
    [ConformanceProbe("timeline-zero-length-clip")]
    public class TimelineZeroLengthClipProbe : Probe
    {
        // Case "sequence": 0.4s clip followed immediately by 0-length non-empty clip [0.4, 0.9) with LoopMode.On.
        public GameObject seqRoot;
        public PlayableDirector seqDirector;
        public AnimationClip seqZeroClip;
        public Transform seqBody;
        public GameObject seqProp;

        // Case "infinite": 0-length non-empty m_InfiniteClip paired with a 0.5s ActivationTrack(LeaveAsIs).
        public GameObject infRoot;
        public PlayableDirector infDirector;
        public AnimationClip infZeroClip;
        public GameObject infTarget;
        public Transform infBody;
        public GameObject infProp;

        // Case "infinite-sole": 0-length non-empty m_InfiniteClip as the sole track of a BasedOnClips Hold timeline.
        public GameObject soleRoot;
        public PlayableDirector soleDirector;
        public AnimationClip soleZeroClip;
        public Transform soleBody;
        public GameObject soleProp;

        // Case "extrapolation": 0-length non-empty clip [0.2, 0.5) with Hold pre-extrapolation, Loop post-extrapolation,
        // LoopMode.On, timeScale = 2, clipIn = 0.25, paired with a 0.8s ActivationTrack(LeaveAsIs).
        public GameObject extrapRoot;
        public PlayableDirector extrapDirector;
        public AnimationClip extrapZeroClip;
        public GameObject extrapTarget;
        public Transform extrapBody;
        public GameObject extrapProp;

        public override int Frames { get { return 60; } }

        int MaxFrame()
        {
            if (Conf.Case == "sequence") return 52;
            if (Conf.Case == "infinite") return 32;
            if (Conf.Case == "infinite-sole") return 15;
            return 48;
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
            if (Conf.Case == "sequence")
            {
                Hook(seqDirector, "seq");
                seqRoot.SetActive(true);
            }
            else if (Conf.Case == "infinite")
            {
                Hook(infDirector, "inf");
                infRoot.SetActive(true);
            }
            else if (Conf.Case == "infinite-sole")
            {
                Hook(soleDirector, "sole");
                soleRoot.SetActive(true);
            }
            else if (Conf.Case == "extrapolation")
            {
                Hook(extrapDirector, "extrap");
                extrapRoot.SetActive(true);
            }
        }

        protected override void Step()
        {
            if (Frame == 0)
            {
                Conf.Begin("init");
                if (Conf.Case == "sequence")
                {
                    Conf.Add("clipEmpty", seqZeroClip.empty ? 1 : 0);
                    Conf.Add("clipLen", Conf.F(seqZeroClip.length));
                    Conf.Add("dur", Conf.D(seqDirector.duration));
                }
                else if (Conf.Case == "infinite")
                {
                    Conf.Add("clipEmpty", infZeroClip.empty ? 1 : 0);
                    Conf.Add("clipLen", Conf.F(infZeroClip.length));
                    Conf.Add("dur", Conf.D(infDirector.duration));
                }
                else if (Conf.Case == "infinite-sole")
                {
                    Conf.Add("clipEmpty", soleZeroClip.empty ? 1 : 0);
                    Conf.Add("clipLen", Conf.F(soleZeroClip.length));
                    Conf.Add("dur", Conf.D(soleDirector.duration));
                }
                else if (Conf.Case == "extrapolation")
                {
                    Conf.Add("clipEmpty", extrapZeroClip.empty ? 1 : 0);
                    Conf.Add("clipLen", Conf.F(extrapZeroClip.length));
                    Conf.Add("dur", Conf.D(extrapDirector.duration));
                }
                Conf.End();
            }
            if (Frame >= MaxFrame()) Finish();
        }

        void LateUpdate()
        {
            Conf.Begin("frame");
            Conf.Add("i", Frame);
            if (Conf.Case == "sequence")
            {
                Conf.Add("t", Conf.D(seqDirector.time));
                Conf.Add("st", seqDirector.state == PlayState.Playing ? "play" : "pause");
                Conf.Add("x", Conf.F(seqBody.localPosition.x));
                Conf.Add("y", Conf.F(seqBody.localPosition.y));
                Conf.Add("prop", seqProp.activeSelf ? 1 : 0);
            }
            else if (Conf.Case == "infinite")
            {
                Conf.Add("t", Conf.D(infDirector.time));
                Conf.Add("st", infDirector.state == PlayState.Playing ? "play" : "pause");
                Conf.Add("act", infTarget.activeSelf ? 1 : 0);
                Conf.Add("x", Conf.F(infBody.localPosition.x));
                Conf.Add("y", Conf.F(infBody.localPosition.y));
                Conf.Add("prop", infProp.activeSelf ? 1 : 0);
            }
            else if (Conf.Case == "infinite-sole")
            {
                Conf.Add("t", Conf.D(soleDirector.time));
                Conf.Add("st", soleDirector.state == PlayState.Playing ? "play" : "pause");
                Conf.Add("x", Conf.F(soleBody.localPosition.x));
                Conf.Add("y", Conf.F(soleBody.localPosition.y));
                Conf.Add("prop", soleProp.activeSelf ? 1 : 0);
            }
            else if (Conf.Case == "extrapolation")
            {
                Conf.Add("t", Conf.D(extrapDirector.time));
                Conf.Add("st", extrapDirector.state == PlayState.Playing ? "play" : "pause");
                Conf.Add("act", extrapTarget.activeSelf ? 1 : 0);
                Conf.Add("x", Conf.F(extrapBody.localPosition.x));
                Conf.Add("y", Conf.F(extrapBody.localPosition.y));
                Conf.Add("prop", extrapProp.activeSelf ? 1 : 0);
            }
            Conf.End();
        }
    }
}

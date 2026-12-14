using UnityEngine;
using UnityEngine.Playables;
using UnityEngine.Timeline;

namespace RadicalConformance
{
    [ConformanceProbe("timeline-handoff")]
    public class TimelineHandoffProbe : Probe
    {
        public Animator actor;
        public Transform body;
        public SpriteRenderer art;
        public PlayableDirector director;
        public AnimationTrack track;

        public override int Frames { get { return 14; } }

        protected override void Step()
        {
            switch (Frame)
            {
                case 0:
                    actor.applyRootMotion = Conf.Case != "plain" && Conf.Case != "stop-plain";
                    actor.keepAnimatorStateOnDisable = Conf.Case == "keep";
                    actor.Play("Stay", 0, 0f);
                    actor.Update(0f);
                    break;
                case 2:
                    director.Play();
                    director.time = 0.5;
                    director.Evaluate();
                    break;
                case 4:
                    if (Conf.Case == "stop" || Conf.Case == "stop-plain") director.Stop();
                    else
                    {
                        director.playableGraph.GetRootPlayable(0).SetSpeed(0);
                        director.SetGenericBinding(track, null);
                    }
                    if (Conf.Case != "enabled") actor.enabled = false;
                    break;
                case 5:
                    if (Conf.Case == "enabled") break;
                    actor.enabled = true;
                    if (Conf.Case != "no-rebind") actor.Rebind();
                    actor.updateMode = AnimatorUpdateMode.UnscaledTime;
                    actor.cullingMode = AnimatorCullingMode.AlwaysAnimate;
                    actor.Play(0, 0, 0f);
                    actor.Update(0f);
                    break;
                case 9:
                    if (Conf.Case != "stop" && Conf.Case != "stop-plain")
                    {
                        director.SetGenericBinding(track, actor);
                        director.playableGraph.GetRootPlayable(0).SetSpeed(1);
                    }
                    break;
                case 12: Finish(); break;
            }
        }

        void LateUpdate()
        {
            Conf.Begin("frame");
            Conf.Add("i", Frame);
            Conf.Add("root", Conf.P(actor.transform.localPosition.x));
            Conf.Add("child", Conf.P(body.localPosition.x));
            Conf.Add("alpha", Conf.P(art.color.a));
            Conf.End();
        }
    }
}

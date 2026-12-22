using UnityEngine;
using UnityEngine.Playables;
using UnityEngine.Timeline;

namespace RadicalConformance
{
    [ConformanceProbe("timeline-rebind-handoff")]
    public class TimelineRebindHandoffProbe : Probe
    {
        // Handoff fixture (stop-stay-wd, stop-from-idle, unbind-stay-wd, keep-rebind, stop-keep-same-frame)
        public GameObject handoffRoot;
        public Animator actor;
        public Transform art;
        public SpriteRenderer artRenderer;
        public Transform untouched;
        public Transform other;
        public Sprite sprIdle;
        public Sprite sprDead;
        public PlayableDirector director;
        public AnimationTrack track;

        // Surgical rebind fixture (surgical)
        public GameObject surgicalRoot;
        public PlayableDirector surgicalDirector;
        public AnimationTrack trackA;
        public AnimationTrack trackB;
        public Animator actorA;
        public Transform bodyA;
        public Transform bodyB;
        public GameObject prop;

        public override int Frames { get { return 34; } }

        void Awake()
        {
            if (Conf.Case == "surgical")
            {
                surgicalRoot.SetActive(true);
            }
            else
            {
                handoffRoot.SetActive(true);
                if (Conf.Case == "unbind-stay-wd" || Conf.Case == "keep-rebind")
                    director.extrapolationMode = DirectorWrapMode.Hold;
            }
        }

        protected override void Step()
        {
            if (Conf.Case == "stop-stay-wd")
            {
                if (Frame == 0)
                {
                    actor.Play("DeadEmpty", 0, 0f);
                    actor.Update(0f);
                }
                else if (Frame == 2)
                {
                    untouched.localPosition = new Vector3(9f, 0f, 0f);
                    director.Play();
                }
                else if (Frame == 16)
                {
                    actor.Play("DeadOther", 0, 0f);
                }
                else if (Frame == 18)
                {
                    actor.Play("DeadEmpty", 0, 0f);
                }
                else if (Frame == 20)
                {
                    actor.Rebind();
                }
                else if (Frame == 22)
                {
                    Finish();
                }
            }
            else if (Conf.Case == "stop-from-idle")
            {
                if (Frame == 0)
                {
                    actor.Play("Idle", 0, 0f);
                    actor.Update(0f);
                }
                else if (Frame == 2)
                {
                    director.Play();
                }
                else if (Frame == 8)
                {
                    director.Stop();
                    actor.Play("DeadOther", 0, 0f);
                }
                else if (Frame == 12)
                {
                    actor.Play("Idle", 0, 0f);
                }
                else if (Frame == 15)
                {
                    Finish();
                }
            }
            else if (Conf.Case == "unbind-stay-wd")
            {
                if (Frame == 0)
                {
                    actor.Play("DeadEmpty", 0, 0f);
                    actor.Update(0f);
                }
                else if (Frame == 2)
                {
                    untouched.localPosition = new Vector3(9f, 0f, 0f);
                    director.Play();
                }
                else if (Frame == 6)
                {
                    director.SetGenericBinding(track, null);
                }
                else if (Frame == 10)
                {
                    actor.Play("DeadOther", 0, 0f);
                }
                else if (Frame == 12)
                {
                    actor.Play("DeadEmpty", 0, 0f);
                }
                else if (Frame == 14)
                {
                    actor.Rebind();
                }
                else if (Frame == 16)
                {
                    Finish();
                }
            }
            else if (Conf.Case == "keep-rebind")
            {
                if (Frame == 0)
                {
                    actor.keepAnimatorStateOnDisable = true;
                    actor.Play("DeadEmpty", 0, 0f);
                    actor.Update(0f);
                }
                else if (Frame == 2)
                {
                    director.Play();
                }
                else if (Frame == 4)
                {
                    director.SetGenericBinding(track, null);
                }
                else if (Frame == 5)
                {
                    actor.enabled = false;
                }
                else if (Frame == 6)
                {
                    actor.enabled = true;
                    actor.Rebind();
                    actor.Play("DeadEmpty", 0, 0f);
                    actor.Update(0f);
                }
                else if (Frame == 8)
                {
                    Finish();
                }
            }
            else if (Conf.Case == "stop-keep-same-frame")
            {
                if (Frame == 0)
                {
                    actor.keepAnimatorStateOnDisable = true;
                    actor.Play("DeadEmpty", 0, 0f);
                    actor.Update(0f);
                }
                else if (Frame == 2)
                {
                    director.Play();
                }
                else if (Frame == 4)
                {
                    director.Stop();
                    actor.enabled = false;
                }
                else if (Frame == 5)
                {
                    actor.enabled = true;
                    actor.Rebind();
                    actor.Play("DeadEmpty", 0, 0f);
                    actor.Update(0f);
                }
                else if (Frame == 7)
                {
                    Finish();
                }
            }
            else if (Conf.Case == "surgical")
            {
                if (Frame == 1) surgicalDirector.Play();
                else if (Frame == 5) surgicalDirector.SetGenericBinding(trackA, null);
                else if (Frame == 8) surgicalDirector.SetGenericBinding(trackA, actorA);
                else if (Frame == 10) surgicalDirector.ClearGenericBinding(trackA);
                else if (Frame == 25) surgicalDirector.Stop();
                else if (Frame == 28) Finish();
            }
        }

        string SpriteTag(Sprite s)
        {
            if (s == sprIdle) return "idle";
            if (s == sprDead) return "dead";
            return s == null ? "null" : s.name;
        }

        void LateUpdate()
        {
            Conf.Begin("frame");
            Conf.Add("i", Frame);
            if (Conf.Case == "surgical")
            {
                Conf.Add("ax", Conf.P(bodyA.localPosition.x));
                Conf.Add("bx", Conf.P(bodyB.localPosition.x));
                Conf.Add("prop", Conf.B(prop.activeSelf));
                Conf.Add("state", surgicalDirector.state == PlayState.Playing ? "play" : "pause");
            }
            else
            {
                Conf.Add("art", Conf.P(art.localPosition.x));
                Conf.Add("spr", SpriteTag(artRenderer.sprite));
                Conf.Add("alpha", Conf.P(artRenderer.color.a));
                Conf.Add("unt", Conf.P(untouched.localPosition.x));
                Conf.Add("oth", Conf.P(other.localPosition.x));
                Conf.Add("state", director.state == PlayState.Playing ? "play" : "pause");
            }
            Conf.End();
        }
    }
}

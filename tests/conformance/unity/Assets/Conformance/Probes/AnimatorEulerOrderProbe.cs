using UnityEngine;
using UnityEngine.Playables;

namespace RadicalConformance
{
    [ConformanceProbe("animator-euler-order")]
    public class AnimatorEulerOrderProbe : Probe
    {
        public Animator[] actors;
        public Animation[] legacy;
        public PlayableDirector director;
        public Transform timelineBody;

        public override int Frames { get { return 8; } }

        static void Record(string label, Quaternion q)
        {
            Conf.Begin(label);
            for (int i = 0; i < 4; ++i)
                Conf.Add("xyzw"[i].ToString(), Mathf.RoundToInt(q[i] * 100000f));
            Conf.End();
        }

        protected override void Step()
        {
            if (Frame == 0)
            {
                foreach (var a in actors) { a.speed = 0; a.Play("Pose", 0, .5f); }
                actors[11].Play("Upper", 1, .5f);
                foreach (var a in legacy) a.Play();
                director.Play();
            }
            if (Frame != 3) return;
            for (int i = 0; i < actors.Length; ++i)
                Record("actor" + i, actors[i].transform.Find("Body").localRotation);
            for (int i = 0; i < legacy.Length; ++i)
                Record("legacy" + i, legacy[i].transform.Find("Body").localRotation);
            Record("timeline", timelineBody.localRotation);
            var v = new Vector3(-15.93f, 79.484f, 165.927f);
            timelineBody.localEulerAngles = v;
            Record("setter", timelineBody.localRotation);
            Record("api", Quaternion.Euler(v));
            Finish();
        }
    }
}

using UnityEngine;
using UnityEngine.SceneManagement;

namespace RadicalConformance
{
    [ConformanceProbe("physics3d-joint-scene-order")]
    public class JointSceneOrderProbe : Probe
    {
        public override int Frames { get { return 30; } }
        int step;
        Transform group;
        Transform fork;

        protected override void Step()
        {
            if (Frame == 0) SceneManager.LoadScene("SceneJoints", LoadSceneMode.Additive);
        }

        void FixedUpdate()
        {
            if (step == 0)
            {
                var loaded = GameObject.Find("SceneJoints");
                if (loaded == null) return;
                group = loaded.transform;
                fork = transform.GetChild(0);
            }
            // Keep one later constraint alive to prevent the ID pool from shrinking.
            if (step == 1) transform.GetChild(1).gameObject.SetActive(true);
            if (step == 2)
            {
                int count = group.childCount;
                for (int i = 0; i < count; ++i)
                    group.GetChild(Conf.Case == "reverse" ? count - 1 - i : i).gameObject.SetActive(false);
            }
            if (step == 4) fork.gameObject.SetActive(true);
            if (step == 5)
            {
                for (int i = 0; i < fork.childCount; ++i)
                {
                    var offset = new Vector3((7 * i % 5 - 2) / 64f, (3 * i % 7 - 3) / 128f, (i % 3 - 1) / 64f);
                    fork.GetChild(i).localPosition += offset;
                }
                Physics.SyncTransforms();
            }
            if (step == 6)
            {
                Conf.Line("branch " + Conf.P(fork.GetChild(3).localPosition.y) +
                          " tip " + Conf.P(fork.GetChild(7).localPosition.x));
                Finish();
            }
            ++step;
        }
    }
}

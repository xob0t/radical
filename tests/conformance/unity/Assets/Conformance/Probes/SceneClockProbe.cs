using UnityEngine;
using UnityEngine.SceneManagement;

namespace RadicalConformance
{
    [ConformanceProbe("scene-clock")]
    public class SceneClockProbe : Probe
    {
        public override int Frames { get { return 8; } }

        protected override void Step()
        {
            if (Frame == 1)
            {
                transform.SetParent(null, false);
                DontDestroyOnLoad(gameObject);
                DontDestroyOnLoad(Runner.Instance.gameObject);
                if (Conf.Case == "paused") Time.timeScale = 0;
                SceneManager.LoadScene("SceneClock", Conf.Case == "additive"
                    ? LoadSceneMode.Additive : LoadSceneMode.Single);
            }
            if (SceneClockLog.Updated) Finish();
        }
    }
}

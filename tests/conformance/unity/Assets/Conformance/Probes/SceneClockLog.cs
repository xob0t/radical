using UnityEngine;
using UnityEngine.SceneManagement;

namespace RadicalConformance
{
    public class SceneClockLog : MonoBehaviour
    {
        public static bool Updated;

        static void Mark(string phase)
        {
            // The first scene starts at time zero. Its clock still equals Time.time.
            float level = Time.timeSinceLevelLoad;
            string clock = level == 0 ? "zero" : level == Time.time ? "original" : "other";
            Conf.Line(phase + " clock=" + clock + " paused=" + Conf.B(Time.timeScale == 0));
        }

        void Awake()
        {
            Mark("Awake");
            SceneManager.activeSceneChanged += Changed;
            SceneManager.sceneLoaded += Loaded;
        }

        void OnEnable() { Mark("OnEnable"); }
        void Changed(Scene previous, Scene current) { Mark("activeSceneChanged"); }
        void Loaded(Scene scene, LoadSceneMode mode) { Mark("sceneLoaded"); }
        void Start() { Mark("Start"); }

        void Update()
        {
            if (Updated) return;
            Mark("Update");
            Updated = true;
            SceneManager.activeSceneChanged -= Changed;
            SceneManager.sceneLoaded -= Loaded;
        }
    }
}

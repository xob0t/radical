using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("application-quit")]
    public class ApplicationQuitProbe : Probe
    {
        static int requested, received;

        protected override void Step()
        {
            if (Frame != 0) return;
            new GameObject("disabled").AddComponent<ApplicationQuitProbe>().enabled = false;
            new GameObject("inactive").AddComponent<ApplicationQuitProbe>().gameObject.SetActive(false);
            var never = new GameObject("never active");
            never.SetActive(false);
            never.AddComponent<ApplicationQuitProbe>();
            Destroy(new GameObject("retired").AddComponent<ApplicationQuitProbe>().gameObject);

            requested = Time.frameCount;
            Application.Quit();
            Application.Quit();
            Conf.Line("after requests");
        }

        void LateUpdate()
        {
            if (Frame == 0) Conf.Line("late update");
        }

        void OnApplicationQuit()
        {
            // Don't depend on the order of two instances of the same script.
            int bit = name == "application-quit" ? 1 : name == "disabled" ? 2 : 0;
            if (bit == 0 || (received & bit) != 0)
                Conf.Line("ERROR unexpected quit " + name);
            received |= bit;
            if (received == 3)
            {
                Conf.Line("quit active and disabled, frame delta " + (Time.frameCount - requested));
                Conf.Line("END");
            }
        }
    }
}

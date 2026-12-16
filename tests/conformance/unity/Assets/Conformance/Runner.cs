// The runner: activates the probe the command line names and ends the run when it is done (Conf.cs).
using UnityEngine;

namespace RadicalConformance
{
    [DefaultExecutionOrder(-1000)]
    public class Runner : MonoBehaviour
    {
        public static Runner Instance;
        public Transform probes;
        Probe m_probe;
        int m_frames;
        bool m_quit;

        void Awake()
        {
            Instance = this;
            Application.logMessageReceived += OnLog;
            AudioListener.volume = 0f;
            AudioListener.pause = true;
            string fps = Conf.Arg("-conf-fps");
            if (fps != null) Time.captureFramerate = int.Parse(fps);
            Conf.Open(Conf.Arg("-conf-out"));
            Conf.Case = Conf.Arg("-conf-case") ?? "default";
            string name = Conf.Arg("-conf-probe");
            Transform root = name != null && probes != null ? probes.Find(name) : null;
            if (root == null)
            {
                Conf.Line("ERROR no probe " + (name ?? "(none)"));
                Quit();
                return;
            }
            Conf.Line("BEGIN " + name + " " + Conf.Case);
            root.gameObject.SetActive(true);
            m_probe = root.GetComponent<Probe>();
        }

        static void OnLog(string message, string stack, LogType type)
        {
            if (type == LogType.Exception || type == LogType.Error || type == LogType.Assert)
                Conf.Line("LOG " + type + " " + message.Replace('\n', ' '));
        }

        void LateUpdate()
        {
            if (m_quit) return;
            m_frames++;
            // The frame after the probe finished (every LateUpdate of its last frame has run), or the probe's own frame
            // count plus a margin: a probe that never finishes still ends the run.
            if (Conf.Done && Time.frameCount > Conf.DoneFrame) { Quit(); return; }
            if (!Conf.Done && m_probe != null && m_frames > m_probe.Frames + 10)
            {
                Conf.Line("ERROR probe did not finish");
                Quit();
            }
        }

        void Quit()
        {
            m_quit = true;
            Conf.DoneFrame = -1;
            Conf.Line("END");
            Conf.Close();
            Application.Quit();
        }

        // A probe that calls Application.Quit itself can still write its result in OnApplicationQuit.
        // Don't close the stream in that message here: Unity doesn't order the two receivers.
    }
}

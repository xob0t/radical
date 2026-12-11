// Messages that return IEnumerator: Unity runs `IEnumerator Start()` and a SendMessage receiver
// returning IEnumerator as coroutines on their script, the first step inside the call. Radical used to drop the
// enumerator, so nothing in the method ran.
// Cases: `start` (IEnumerator Start only), `send` (SendMessage and BroadcastMessage only), `order` (both, so the
// two coroutines resume on the same frames: the order Unity resumes them in).
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("message-coroutine")]
    public class MessageCoroutineProbe : Probe
    {
        public static MessageCoroutineProbe Instance;
        public GameObject receiver;
        public int ProbeFrame { get { return Frame; } }
        public override int Frames { get { return 10; } }

        void Awake() { Instance = this; }

        protected override void Step()
        {
            if (Conf.Case == "start")
            {
                if (Frame == 4) Finish();
                return;
            }
            if (Frame == 1)
            {
                Conf.Line("send Launch");
                receiver.SendMessage("Launch", 3);
                Conf.Line("sent Launch");
            }
            if (Frame == 6)
            {
                Conf.Line("broadcast Launch");
                gameObject.BroadcastMessage("Launch", 1);
                Conf.Line("broadcast done");
            }
            if (Frame == 8) Finish();
        }
    }
}

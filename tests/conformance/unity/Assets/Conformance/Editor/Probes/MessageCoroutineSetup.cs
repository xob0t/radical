// The message-coroutine probe (MessageCoroutineProbe.cs): its Receiver child.
using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class MessageCoroutineSetup
    {
        [ProbeSetup]
        static void Setup(MessageCoroutineProbe probe)
        {
            GameObject receiver = Child(probe.transform, "Receiver");
            receiver.AddComponent<CoroutineReceiver>();
            probe.receiver = receiver;
        }
    }
}

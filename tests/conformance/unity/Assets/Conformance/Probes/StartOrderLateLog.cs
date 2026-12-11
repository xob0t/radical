// The start-order probe's anim-event-late case: on the object the AnimationEvent turns on, its LateUpdate, to show whether
// a script without a Start, turned on after the Update pass, gets that frame's LateUpdate.
using UnityEngine;

namespace RadicalConformance
{
    public class StartOrderLateLog : MonoBehaviour
    {
        void LateUpdate()
        {
            if (Conf.Case == "anim-event-late" && StartOrderProbe.CurrentFrame <= 3) Conf.Line("late Evented " + StartOrderProbe.CurrentFrame);
        }
    }
}

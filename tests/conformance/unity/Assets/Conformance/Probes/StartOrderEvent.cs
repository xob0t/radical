// The start-order probe's AnimationEvent receiver (anim-event case): on the Animator's GameObject, it turns its target
// on from the event, as a game's animation does when it activates an object (Mother Russia Bleeds' 6-3 tank, whose
// escape animation activates the fleeing boss).
using UnityEngine;

namespace RadicalConformance
{
    public class StartOrderEvent : MonoBehaviour
    {
        public GameObject target;

        public void OnActivate()
        {
            Conf.Line("event activate " + target.name);
            target.SetActive(true);
        }
    }
}

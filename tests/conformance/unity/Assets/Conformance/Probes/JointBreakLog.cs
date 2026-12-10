// The joint probe's OnJointBreak2D receiver (JointProbe.cs, case break).
using UnityEngine;

namespace RadicalConformance
{
    public class JointBreakLog : MonoBehaviour
    {
        void OnJointBreak2D(Joint2D joint) { JointProbe.Instance.Broke(joint); }
    }
}

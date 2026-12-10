// The base of every probe (Runner.cs picks one; Conf.cs has the arguments and the output format).
using UnityEngine;

namespace RadicalConformance
{
    // A probe logs from its own frame counter (Frame, from 0 at its first Update) and says when it is done.
    public abstract class Probe : MonoBehaviour
    {
        protected int Frame = -1;
        public virtual int Frames { get { return 1; } }

        protected virtual void Update()
        {
            Frame++;
            Step();
        }

        protected virtual void Step() { }

        protected void Finish()
        {
            if (!Conf.Done) Conf.DoneFrame = Time.frameCount;
        }
    }
}

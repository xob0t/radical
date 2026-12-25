using UnityEngine;

namespace RadicalConformance
{
    public class ParticleStopCallbackLogger : MonoBehaviour
    {
        public int startFrame;
        public int calls;
        public int firstFrame = -1;

        void OnParticleSystemStopped()
        {
            calls++;
            if (firstFrame < 0)
                firstFrame = Time.frameCount - startFrame;
        }
    }
}

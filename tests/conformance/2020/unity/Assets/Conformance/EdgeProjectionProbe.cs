using UnityEngine;
using UnityEngine.AI;
using UnityEngine.SceneManagement;

namespace RadicalConformance
{
    [ConformanceProbe("edge-projection")]
    public class EdgeProjectionProbe : Probe
    {
        public override int Frames { get { return 2; } }

        protected override void Step()
        {
            if (Frame == 0)
            {
                SceneManager.LoadScene("Ramp", LoadSceneMode.Additive);
                return;
            }

            // Offset just outside the diagonal at the inside corner of each lane.
            for (int lane = 0; lane <= 20; lane += 20)
            {
                for (int i = 1; i < 16; ++i)
                {
                    float t = i / 16f;
                    var point = new Vector3(lane - 0.5f - 0.5f * t - 0.05f, 0, t * 2 / 3 - 0.0375f);
                    NavMeshHit hit;
                    if (!NavMesh.SamplePosition(point, out hit, 0.5f, NavMesh.AllAreas))
                        Conf.Line("ERROR no edge");
                    else
                        Conf.Line(Conf.V(hit.position));
                }
            }
            Finish();
        }
    }
}

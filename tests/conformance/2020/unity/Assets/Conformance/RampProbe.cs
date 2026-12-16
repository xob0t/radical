using UnityEngine;
using UnityEngine.AI;
using UnityEngine.SceneManagement;

namespace RadicalConformance
{
    [ConformanceProbe("ramp")]
    public class RampProbe : Probe
    {
        public override int Frames { get { return 302; } }
        NavMeshAgent agent;

        static string Point(Vector3 v)
        {
            return Conf.P(v.x) + "," + Conf.P(v.y) + "," + Conf.P(v.z);
        }

        protected override void Step()
        {
            if (Frame == 0)
            {
                SceneManager.LoadScene("Ramp", LoadSceneMode.Additive);
                return;
            }
            if (Frame == 1)
            {
                bool flat = Conf.Case == "flat";
                int lane = flat ? 0 : 20;
                var walker = new GameObject("Walker");
                float height = flat ? 0 : 7.5f * Mathf.Tan(16 * Mathf.Deg2Rad);
                walker.transform.position = new Vector3(lane - 0.1f, height, -7.5f);
                agent = walker.AddComponent<NavMeshAgent>();
                agent.speed = 5;
                agent.acceleration = 50;
                agent.autoBraking = false;
                agent.obstacleAvoidanceType = Conf.Case == "unassisted" ?
                    ObstacleAvoidanceType.NoObstacleAvoidance : ObstacleAvoidanceType.HighQualityObstacleAvoidance;
                if (!agent.SetDestination(new Vector3(lane - 8, 0, 1.5f)))
                    Conf.Line("ERROR destination rejected");
                return;
            }

            Conf.Begin("frame");
            Conf.Add("tick", Frame - 2);
            Conf.Add("pending", Conf.B(agent.pathPending));
            Conf.Add("path", Conf.B(agent.hasPath));
            Conf.Add("target", Point(agent.steeringTarget));
            Conf.Add("desired", Point(agent.desiredVelocity));
            Conf.Add("velocity", Point(agent.velocity));
            Conf.Add("position", Point(agent.nextPosition));
            Conf.End();
            if (Frame == Frames - 1)
            {
                if (agent.nextPosition.z <= 0) Conf.Line("ERROR walker never crossed the bend");
                Finish();
            }
        }
    }
}

using UnityEngine;
using UnityEngine.AI;
using UnityEngine.SceneManagement;

namespace RadicalConformance
{
    [ConformanceProbe("navmesh-steering")]
    public class NavMeshSteeringProbe : Probe
    {
        public override int Frames { get { return 52; } }
        NavMeshAgent agent;

        static string XZ(Vector3 v) { return Conf.P(v.x) + "," + Conf.P(v.z); }

        protected override void Step()
        {
            if (Frame == 0)
            {
                SceneManager.LoadScene("NavMeshSteering", LoadSceneMode.Additive);
                return;
            }
            if (Frame == 1)
            {
                agent = new GameObject("Walker").AddComponent<NavMeshAgent>();
                agent.speed = 4;
                agent.acceleration = 10;
                agent.updateRotation = false;
                agent.autoBraking = false;
                agent.obstacleAvoidanceType = ObstacleAvoidanceType.NoObstacleAvoidance;
                Conf.Line("start " + Conf.B(agent.SetDestination(new Vector3(8, 0, 0))));
                return;
            }
            if (Frame == 26)
            {
                Conf.Line("turn " + Conf.B(agent.SetDestination(agent.transform.position + Vector3.forward * 8)));
                Time.timeScale = 0.25f;
            }
            if (Frame == 34) Time.timeScale = 1;
            if (Frame < 6 || (Frame >= 26 && Frame <= 29) || Frame == 34 || Frame == 35 || Frame == 51)
                Conf.Line(Frame + " pos " + XZ(agent.transform.position) + " velocity " + XZ(agent.velocity) +
                          " desired " + XZ(agent.desiredVelocity));
            if (Frame == 51) Finish();
        }
    }
}

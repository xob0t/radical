using UnityEngine;
using UnityEngine.AI;
using UnityEngine.SceneManagement;

namespace RadicalConformance
{
    [ConformanceProbe("navmesh-boundary")]
    public class NavMeshBoundaryProbe : Probe
    {
        public override int Frames { get { return 154; } }
        NavMeshAgent agent;
        bool bend, slowed, resumed;
        float minimum;

        void Begin(bool avoid, bool clear)
        {
            var walker = new GameObject("Walker");
            walker.transform.position = new Vector3(-3, 0, clear ? 8 : 0.2f);
            agent = walker.AddComponent<NavMeshAgent>();
            agent.speed = 5;
            agent.acceleration = 50;
            agent.autoBraking = false;
            agent.obstacleAvoidanceType = avoid ? ObstacleAvoidanceType.HighQualityObstacleAvoidance :
                                                   ObstacleAvoidanceType.NoObstacleAvoidance;
            agent.SetDestination(new Vector3(clear ? 8 : 1.35f, 0, clear ? 8 : 0.3f));
            bend = slowed = resumed = false;
            minimum = 5;
        }

        void Observe()
        {
            if (!agent.hasPath || agent.pathPending) return;
            float speed = agent.desiredVelocity.magnitude;
            if ((agent.steeringTarget - agent.destination).sqrMagnitude > 0.01f)
            {
                bend = true;
                if (speed < 3.5f) slowed = true;
            }
            else if (slowed && speed > 4.9f) resumed = true;
            minimum = Mathf.Min(minimum, speed);
        }

        void End(string name)
        {
            Conf.Line(name + " bend " + Conf.B(bend) + " slowed " + Conf.B(slowed) +
                      " resumed " + Conf.B(resumed) + " full " + Conf.B(minimum > 4.99f) +
                      " advanced " + Conf.B(agent.nextPosition.x > 0));
            Destroy(agent.gameObject);
        }

        protected override void Step()
        {
            if (Frame == 0) SceneManager.LoadScene("NavMeshBoundary", LoadSceneMode.Additive);
            else if (Frame == 1) Begin(true, false);
            else if (Frame == 85) End("wall");
            else if (Frame == 86) Begin(false, false);
            else if (Frame == 121) End("disabled");
            else if (Frame == 122) Begin(true, true);
            else if (Frame == 153)
            {
                End("clear");
                Finish();
            }
            else if (Frame < 153) Observe();
        }
    }
}

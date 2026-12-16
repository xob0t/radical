using UnityEngine;
using UnityEngine.AI;
using UnityEngine.SceneManagement;

namespace RadicalConformance
{
    [ConformanceProbe("carved-tangent")]
    public class CarvedTangentProbe : Probe
    {
        public override int Frames { get { return 64; } }
        NavMeshAgent agent;
        Vector3 start;
        bool slowed;

        protected override void Step()
        {
            if (Frame == 0) SceneManager.LoadScene("CarvedTangent", LoadSceneMode.Additive);
            if (Frame < 10) return;
            if (Frame == 10)
            {
                var box = GameObject.Find("TangentBox").transform;
                NavMeshHit hit;
                if (NavMesh.SamplePosition(box.position - Vector3.up, out hit, 0.25f, NavMesh.AllAreas))
                    Conf.Line("ERROR obstacle did not carve");
                // Start 5 cm before the expanded corner, 3 cm outside the long side.
                float side = Conf.Case == "east" ? 1 : -1;
                start = box.TransformPoint(new Vector3(-1.45f * side, -1, -1.38f));
                var walker = new GameObject("Walker");
                walker.transform.position = start;
                agent = walker.AddComponent<NavMeshAgent>();
                agent.speed = 5;
                agent.acceleration = 50;
                agent.autoBraking = false;
                agent.obstacleAvoidanceType = ObstacleAvoidanceType.HighQualityObstacleAvoidance;
                if (!agent.SetDestination(box.TransformPoint(new Vector3(1.6f * side, -1, -0.4f))))
                    Conf.Line("ERROR destination rejected");
                return;
            }
            if (agent.hasPath && !agent.pathPending && agent.desiredVelocity.magnitude < 0.95f * agent.speed)
                slowed = true;
            if (Frame != Frames - 1) return;
            if (Mathf.Abs(agent.nextPosition.x - start.x) < 1) Conf.Line("ERROR missed tangent");
            Conf.Line("slowed " + Conf.B(slowed));
            Finish();
        }
    }
}
